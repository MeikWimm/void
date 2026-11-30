#!/usr/bin/env python3
"""vlc — Compiler für VL, die kleine, streng statische Sprache von void.

    tools/vlc.py programs/hallo.vl -o build/programs/hallo.vbc   (Bytecode)
    tools/vlc.py programs/hallo.vl -S                             (Assembler-Text ausgeben)

VL wird in void-Assembler übersetzt (tools/vasm.py) und daraus in Bytecode.
Spezifikation: docs/vl.md. Die wichtigsten Regeln (alle zur Übersetzungszeit):

  - Typen: int, bool, handle, ptr, str; seit VL 2.0 (Etappe 16) auch Strukturen,
    Felder [N]T, Ausschnitte []T und Verweise &Struktur. Keine stillen Umwandlungen.
  - Jede Variable hat einen Typ und einen Anfangswert; kein Überdecken (Shadowing).
  - Variablen und Parameter, die nie gelesen werden, sind Fehler (außer Namen mit _).
  - Ergebnisse von Funktionen dürfen nicht stillschweigend verworfen werden: _ = f();
  - Jeder Weg durch eine Funktion mit Ergebnis endet mit return.
  - Code nach return/break/continue ist ein Fehler.
  - Zugriffe auf Puffer, Felder, Ausschnitte und Texte werden zur Laufzeit geprüft.
  - Module: jede Datei ist eines; nur, was "pub" ist, sieht man von außen.

VL 2.0 im Speicher: Strukturen und Felder liegen nur im Programmspeicher (var außerhalb
von Funktionen) — die VM hat keinen Stapelspeicher, nur Locals mit Zahlen und Handles.
Funktionen bekommen sie über Verweise (&Struktur) und Ausschnitte ([]T).
"""
import argparse
import difflib
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import vasm  # noqa: E402

SOURCES = {}            # Datei -> Zeilen (für Fehlermeldungen mit Quelltext)
MAX_ERRORS = 20


class VLError(Exception):
    """Ein Fehler mit Ort (Token), Meldung und Hinweisen."""

    def __init__(self, tok, msg, hints=()):
        super().__init__(msg)
        self.tok, self.msg, self.hints = tok, msg, list(hints)

    def render(self):
        t = self.tok
        if t is None:
            out = ["Fehler: " + self.msg]
        else:
            out = ["%s:%d:%d: Fehler: %s" % (t.file, t.line, t.col, self.msg)]
            lines = SOURCES.get(t.file)
            if lines and 1 <= t.line <= len(lines):
                src = lines[t.line - 1]
                pre = "".join(c if c == "\t" else " " for c in src[:t.col - 1])
                out.append("%5d | %s" % (t.line, src))
                out.append("      | %s^%s" % (pre, "~" * max(0, min(t.length, len(src) - t.col + 1) - 1)))
        for h in self.hints:
            out.append("      = Hinweis: " + h)
        return "\n".join(out)

    def __str__(self):
        return self.render()


class Silent(VLError):
    """Folgefehler eines schon gemeldeten Fehlers (kaputte Struktur, Konstante ...): nicht noch einmal melden."""

    def __init__(self):
        super().__init__(None, "Folgefehler")


class VLErrors(Exception):
    def __init__(self, errors):
        super().__init__("%d Fehler" % len(errors))
        self.errors = errors


def suggest(name, candidates):
    m = difflib.get_close_matches(name, sorted(set(candidates)), n=1, cutoff=0.7)
    return ["meintest du %s?" % m[0]] if m else []


# ============================================================ Lexer

KEYWORDS = {"fn", "let", "const", "buf", "var", "struct", "pub", "if", "else", "while", "for", "in", "new",
            "break", "continue", "return", "true", "false", "import", "as",
            "int", "bool", "handle", "ptr", "str", "byte"}
PRIM_NAMES = ("int", "bool", "handle", "ptr", "str", "byte")
TOKEN_RE = re.compile(r"""
    (?P<ws>[ \t\r]+) | (?P<nl>\n) | (?P<comment>//[^\n]*) |
    (?P<num>0x[0-9a-fA-F]+|[0-9]+) |
    (?P<char>'(?:[^'\\]|\\.)') |
    (?P<str>"(?:[^"\\\n]|\\.)*") |
    (?P<id>[A-Za-z_][A-Za-z0-9_]*) |
    (?P<op>->|\.\.|==|!=|<=|>=|&&|\|\||<<|>>|\+=|-=|[-+*/%&|^<>=!(){}\[\],;:.])
""", re.VERBOSE)


class Tok:
    def __init__(self, kind, val, line, col, length, file):
        self.kind, self.val, self.line, self.col, self.length, self.file = kind, val, line, col, length, file

    def __repr__(self):
        return "%s(%r)" % (self.kind, self.val)


def lex(src, file):
    SOURCES[file] = src.split("\n")
    toks, line, pos, line_start = [], 1, 0, 0
    while pos < len(src):
        m = TOKEN_RE.match(src, pos)
        col = pos - line_start + 1
        if not m:
            if src[pos] in "\"'":
                raise VLError(Tok("?", None, line, col, 1, file),
                              "Text ohne schließendes %s (Texte enden in derselben Zeile)" % src[pos])
            raise VLError(Tok("?", None, line, col, 1, file), "unerwartetes Zeichen %r" % src[pos])
        kind = m.lastgroup
        val = m.group(kind)
        here = Tok(kind, val, line, col, len(val), file)
        if kind == "nl":
            line += 1
            line_start = m.end()
        elif kind in ("ws", "comment"):
            pass
        elif kind == "id" and val in KEYWORDS:
            here.kind = "kw"
            toks.append(here)
        elif kind == "id" and "__" in val:
            # Der Compiler setzt Modulname und Name mit __ zusammen (std__print): ein Name mit __
            # könnte sonst eine Funktion eines anderen Moduls verdecken
            raise VLError(here, "Namen mit __ sind für den Compiler reserviert: %s" % val,
                          ["%s schreiben" % re.sub("_+", "_", val)])
        elif kind == "num":
            if len(val) > 1 and val[0] == "0" and val[1] not in "xX":
                raise VLError(here, "Zahl mit führender 0: %s" % val, ["VL kennt keine Oktalzahlen — %s schreiben" % val.lstrip("0")
                                                                       if val.strip("0") else "0 schreiben"])
            here.val = int(val, 0)
            toks.append(here)
        elif kind in ("char", "str"):
            try:
                b = vasm.parse_string('"' + val[1:-1] + '"')
                if kind == "char":
                    chars = b.decode("utf-8")
                    if len(chars) != 1:
                        raise vasm.AsmError("genau ein Zeichen zwischen ' ' erwartet")
                    here.kind, here.val = "num", ord(chars)
                else:
                    here.val = b
                toks.append(here)
            except vasm.AsmError as e:
                raise VLError(here, str(e))
        else:
            toks.append(here)
        pos = m.end()
    toks.append(Tok("eof", None, line, pos - line_start + 1, 1, file))
    return toks


# ============================================================ AST

class Node:
    def __init__(self, kind, tok, **kw):
        self.kind, self.tok = kind, tok
        self.__dict__.update(kw)


def describe(t):
    if t.kind == "eof":
        return "Dateiende"
    if t.kind == "str":
        return "einen Text"
    return repr(t.val)


class Parser:
    def __init__(self, toks):
        self.toks, self.i = toks, 0

    def peek(self, k=0):
        return self.toks[min(self.i + k, len(self.toks) - 1)]

    def prev(self):
        return self.toks[self.i - 1] if self.i > 0 else self.toks[0]

    def err(self, msg, tok=None, hints=()):
        raise VLError(tok or self.peek(), msg, hints)

    def accept(self, val):
        t = self.peek()
        if t.val == val and t.kind in ("op", "kw"):
            self.i += 1
            return t
        return None

    def expect(self, val):
        t = self.accept(val)
        if t:
            return t
        got = self.peek()
        if val == ";":
            # Ein fehlendes ; meldet man am Ende dessen, was davor steht — nicht erst in der nächsten Zeile
            p = self.prev()
            spot = Tok("pos", None, p.line, p.col + p.length, 1, p.file)
            self.err("';' fehlt (danach kommt %s)" % describe(got), spot)
        hints = []
        if val == "{" and got.val == "=":
            hints.append("Vergleiche schreibt man mit ==")
        if val == ")" and got.kind in ("num", "id", "str"):
            hints.append("fehlt ein Komma zwischen den Argumenten?")
        self.err("'%s' erwartet, gefunden %s" % (val, describe(got)), hints=hints)

    def ident(self, what="Name"):
        t = self.peek()
        if t.kind != "id":
            if t.kind == "kw":
                self.err("%s erwartet — %s ist ein Schlüsselwort von VL" % (what, t.val))
            self.err("%s erwartet, gefunden %s" % (what, describe(t)))
        self.i += 1
        return t

    def type_(self):
        t = self.peek()
        if t.kind == "kw" and t.val in PRIM_NAMES:
            self.i += 1
            return Node("tprim", t, name=t.val)
        if self.accept("["):
            if self.accept("]"):
                return Node("tslice", t, elem=self.type_())
            n = self.expr()
            self.expect("]")
            return Node("tarr", t, size=n, elem=self.type_())
        if self.accept("&"):
            return Node("tref", t, target=self.type_())
        if t.kind == "id":
            self.i += 1
            if self.accept("."):
                n2 = self.ident("Strukturname")
                return Node("tname", n2, mod=t.val, name=n2.val)
            return Node("tname", t, mod=None, name=t.val)
        self.err("Typ erwartet (int, bool, handle, ptr, str, [N]T, []T, &Struktur oder ein Strukturname)")

    def program(self):
        items = []
        while self.peek().kind != "eof":
            t = self.peek()
            if self.accept("import"):
                s = self.peek()
                if s.kind != "str":
                    self.err("import \"datei.vl\"; erwartet")
                self.i += 1
                alias = None
                if self.accept("as"):
                    alias = self.ident("Modulname")
                self.expect(";")
                items.append(Node("import", t, path=s.val.decode(), alias=alias.val if alias else None,
                                  atok=alias or s))
                continue
            pub = self.accept("pub") is not None
            t = self.peek()
            if self.accept("const"):
                name = self.ident()
                self.expect(":")
                ty = self.type_()
                self.expect("=")
                e = self.expr()
                self.expect(";")
                it = Node("const", name, name=name.val, type=ty, value=e)
            elif self.accept("buf"):
                name = self.ident()
                self.expect("[")
                n = self.peek()
                if n.kind != "num" or n.val <= 0:
                    self.err("Puffergröße muss eine positive Zahl sein")
                self.i += 1
                self.expect("]")
                self.expect(";")
                it = Node("buf", name, name=name.val, size=n.val)
            elif self.accept("var"):
                name = self.ident()
                self.expect(":")
                ty = self.type_()
                init = None
                if self.accept("="):
                    init = self.expr()
                self.expect(";")
                it = Node("var", name, name=name.val, type=ty, init=init)
            elif self.accept("struct"):
                name = self.ident("Strukturname")
                self.expect("{")
                fields = []
                while not self.accept("}"):
                    fn_ = self.ident("Feldname")
                    self.expect(":")
                    fields.append((fn_.val, self.type_(), fn_))
                    if not self.accept(","):
                        self.expect("}")
                        break
                it = Node("struct", name, name=name.val, fields=fields)
            elif self.accept("fn"):
                it = self.func()
            else:
                if pub:
                    self.err("nach pub kommt fn, const, buf, var oder struct")
                self.err("fn, const, buf, var, struct oder import erwartet, gefunden %s" % describe(t))
            it.pub = pub
            items.append(it)
        return items

    def func(self):
        name = self.ident("Funktionsname")
        self.expect("(")
        params = []
        if not self.accept(")"):
            while True:
                pn = self.ident("Parametername")
                self.expect(":")
                params.append((pn.val, self.type_(), pn))
                if self.accept(")"):
                    break
                self.expect(",")
        ret = None
        if self.accept("->"):
            ret = self.type_()
        body = self.block()
        return Node("fn", name, name=name.val, params=params, ret=ret, body=body, end=self.prev())

    def block(self):
        self.expect("{")
        stmts = []
        while not self.accept("}"):
            if self.peek().kind == "eof":
                self.err("'}' fehlt (Datei endet in einem Block)")
            stmts.append(self.stmt())
        return stmts

    def stmt(self):
        t = self.peek()
        if self.accept("let"):
            name = self.ident("Variablenname")
            if not self.accept(":"):
                self.err("':' und ein Typ erwartet — VL schreibt jeden Typ hin: let %s: int = ...;" % name.val)
            ty = self.type_()
            self.expect("=")
            e = self.expr()
            self.expect(";")
            return Node("let", name, name=name.val, type=ty, value=e)
        if self.accept("if"):
            return self.if_rest(t)
        if self.accept("while"):
            cond = self.expr()
            return Node("while", t, cond=cond, body=self.block())
        if self.accept("for"):
            name = self.ident("Schleifenvariable")
            self.expect("in")
            lo = self.expr()
            self.expect("..")
            hi = self.expr()
            return Node("for", t, name=name.val, ntok=name, lo=lo, hi=hi, body=self.block())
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
        op = self.peek()
        if self.accept("=") or self.accept("+=") or self.accept("-="):
            v = self.expr()
            self.expect(";")
            if e.kind not in ("var", "index", "field"):
                self.err("links von %s muss eine Variable, ein Element oder ein Strukturfeld stehen" % op.val, t)
            if op.val == "=":
                return Node("assign", op, target=e, value=v)
            return Node("opassign", op, op=op.val[0], target=e, value=v)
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
        if self.accept("&"):
            return Node("addr_of", t, e=self.unary())
        if self.accept("new"):
            # new [n]T: ein Feld mit n Elementen im gewachsenen Programmspeicher (Etappe 17)
            self.expect("[")
            n = self.expr()
            self.expect("]")
            return Node("new", t, count=n, elem=self.type_())
        return self.postfix()

    def postfix(self):
        e = self.primary()
        while True:
            t = self.peek()
            if self.accept("("):
                if e.kind == "var":
                    qual, name, ctok = None, e.name, e.tok
                elif e.kind == "field" and e.base.kind == "var":
                    qual, name, ctok = e.base.name, e.name, e.tok      # modul.funktion(...)
                else:
                    self.err("nur Funktionen können aufgerufen werden", t)
                args = []
                if not self.accept(")"):
                    while True:
                        args.append(self.expr())
                        if self.accept(")"):
                            break
                        self.expect(",")
                e = Node("call", ctok, name=name, qual=qual, args=args)
            elif self.accept("["):
                if self.accept(".."):
                    hi = None if self.peek().val == "]" else self.expr()
                    self.expect("]")
                    e = Node("slice", t, base=e, lo=None, hi=hi)
                    continue
                idx = self.expr()
                if self.accept(".."):
                    hi = None if self.peek().val == "]" else self.expr()
                    self.expect("]")
                    e = Node("slice", t, base=e, lo=idx, hi=hi)
                    continue
                self.expect("]")
                e = Node("index", t, base=e, idx=idx)
            elif self.accept("."):
                n = self.ident("Feldname")
                e = Node("field", n, base=e, name=n.val)
            else:
                return e

    def primary(self):
        t = self.peek()
        if t.kind == "num":
            self.i += 1
            if t.val >= 1 << 63:
                self.err("Zahl zu groß für int (höchstens 2^63 - 1)", t)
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
        self.err("Ausdruck erwartet, gefunden %s" % describe(t))


# ============================================================ Typen

class Ty:
    def __eq__(self, o):
        return isinstance(o, Ty) and self.key() == o.key()

    def __hash__(self):
        return hash(self.key())

    def __ne__(self, o):
        return not self == o


class Prim(Ty):
    def __init__(self, name):
        self.name = name

    def key(self):
        return ("p", self.name)

    def __str__(self):
        return self.name


class Arr(Ty):
    def __init__(self, elem, n):
        self.elem, self.n = elem, n

    def key(self):
        return ("a", self.elem.key(), self.n)

    def __str__(self):
        return "[%d]%s" % (self.n, self.elem)


class Slice(Ty):
    def __init__(self, elem):
        self.elem = elem

    def key(self):
        return ("s", self.elem.key())

    def __str__(self):
        return "[]%s" % self.elem


class RefT(Ty):
    def __init__(self, target):
        self.target = target

    def key(self):
        return ("r", self.target.key())

    def __str__(self):
        return "&%s" % self.target


class StructT(Ty):
    def __init__(self, name, sym):
        self.name, self.sym = name, sym
        self.fields = {}        # Name -> (Typ, Offset)
        self.order = []
        self.size, self.align = 0, 1
        self.state = "neu"      # neu -> wird gebaut -> fertig

    def key(self):
        return ("S", id(self))

    def __str__(self):
        return self.name


INT, BOOL, HANDLE, PTR, STR, BYTE = (Prim(n) for n in PRIM_NAMES)
PRIMS = {"int": INT, "bool": BOOL, "handle": HANDLE, "ptr": PTR, "str": STR, "byte": BYTE}


def is_value(t):
    """Darf in einer lokalen Variablen, einem Parameter stehen?"""
    return t in (INT, BOOL, HANDLE, PTR, STR) or isinstance(t, (Slice, RefT))


def is_mem(t):
    """Darf im Programmspeicher stehen (var, Strukturfeld, Element)?"""
    return t in (INT, BOOL, BYTE) or isinstance(t, (Arr, StructT))


def is_text(t):
    return t == STR or isinstance(t, Slice)


def vm_slots(t):
    if is_text(t):
        return ["i", "i"]           # Adresse, Länge
    return ["h"] if t == HANDLE else ["i"]


def size_of(t):
    if t == BYTE:
        return 1
    if isinstance(t, Arr):
        return t.n * size_of(t.elem)
    if isinstance(t, StructT):
        return t.size
    return 8


def align_of(t):
    if t == BYTE:
        return 1
    if isinstance(t, Arr):
        return align_of(t.elem)
    if isinstance(t, StructT):
        return t.align
    return 8


def elem_of(t):
    return BYTE if t == STR else t.elem


# ============================================================ Eingebaute Funktionen

# Name -> (Parametertypen, Ergebnistyp); None = besondere Behandlung beim Aufruf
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
    "len":      (None, "int"),                  # len(str | []T | [N]T)
    "addr":     (None, "ptr"),                  # Anfangsadresse eines Textes, Ausschnitts oder Speicherplatzes
    "text":     (None, "str"),                  # text(p, n) oder text(b: []byte)
    "size":     (None, "int"),                  # size(puffer | var): Größe in Bytes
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
    "sender":   (None, "handle"),               # sender(rx) / sender(rx, marke): Sendeende zu einem Empfangsende
    "send":     (None, "int"),                  # send(tx, text, h1, ..., h4) -> 0, -1 = niemand empfängt mehr
    "recv":     (["handle", "ptr", "int"], "int"),  # -> Länge, -1 = keine Sender mehr, -2 = Handle-Tabelle voll
    "take":     (["handle", "int"], "handle"),  # i-tes Handle der zuletzt empfangenen Nachricht
    "pending":  (["handle"], "int"),
    # Etappe 18: Marken und Senden ohne Warten
    "badge":    (["handle"], "int"),            # Marke des Sendeendes, über das die letzte Nachricht kam
    "handles":  (["handle"], "int"),            # so viele Handles trug die zuletzt empfangene Nachricht
    "try_send": (None, "int"),                  # wie send, wartet aber nie: -2 = Schlange voll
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
    # Etappe 16: Handle-Listen (ein Kernel-Objekt, das Handles aufbewahrt — wie ein Schlüsselbund)
    "hlist":    (["int"], "handle"),            # neue Liste mit n Plätzen (1..256)
    "hput":     (["handle", "int", "handle"], None),  # hput(liste, i, h): Kopie von h in Platz i (none() leert ihn)
    "hget":     (["handle", "int"], "handle"),  # Kopie aus Platz i in die eigene Tabelle (leer: none())
    "hlen":     (["handle"], "int"),            # Anzahl Plätze
    # Etappe 17: Speicherbänke
    "grow":     (["int"], "int"),               # eigenen Speicher um n Seiten (4 KiB) verlängern -> alte Seiten, -1
    "mem_size": ([], "int"),                    # so groß ist der eigene Speicher gerade (Bytes)
    "bank_limit": (["handle"], "int"),          # Grenze einer Bank (Bytes)
    "bank_used": (["handle"], "int"),           # so viel ist aus ihr bezahlt
    "bank_sub": (["handle", "int"], "handle"),  # Unter-Bank mit so vielen Bytes (leer, wenn es nicht reicht)
    "bank_destroy": (["handle"], "int"),        # alles daraus beenden -> beendete Tasks, -1 = eigene Bank
    "spawn_in": (None, "handle"),               # spawn_in(bank, programm, h1, ..., h8)
    # Etappe 19: Netzkarte (nur der Netz-Dienst hat sie) und recv mit Frist
    "nic_mac":  (["handle"], "int"),            # MAC-Adresse als Zahl (48 Bit)
    "nic_recv": (["handle", "ptr", "int"], "int"),  # (karte, puffer, max) -> Länge des Rahmens, 0 = keiner da
    "nic_send": (["handle", "ptr", "int"], "int"),  # (karte, rahmen, länge) -> 0, -1 Länge ungültig, -2 voll
    "nic_count": (["handle", "int"], "int"),    # Zähler: 0 empfangen, 1 gesendet, 2 voll, 3 kaputt, 4 Interrupts
    "recv_for": (["handle", "ptr", "int", "int"], "int"),  # wie recv, aber höchstens ms warten: -3 = Zeit um
    "sends_to": (["handle", "handle"], "bool"),  # sends_to(h, rx): ist h ein Sendeende des Kanals von rx?
    # Etappe 20: Leinwände, Bildschirm, Zeiger (Farben als 0xRRGGBB)
    "canvas":   (["int", "int"], "handle"),     # neue Leinwand b × h (leer: Bank voll, last_error)
    "canvas_w": (["handle"], "int"),
    "canvas_h": (["handle"], "int"),
    "fill":     (["handle", "int", "int", "int", "int", "int"], None),   # (l, x, y, b, h, farbe)
    "blit":     (["handle", "int", "int", "int", "int", "ptr"], None),   # (l, x, y, b, h, pixel): je Pixel 8 Bytes
    "draw_text": (["handle", "int", "int", "str", "int", "int"], "int"),  # (l, x, y, text, vg, hg) -> Breite; hg -1: durchsichtig
    "canvas_key": (["handle", "int"], None),    # diese Farbe ist beim Zeigen durchsichtig (-1: keine)
    "screen_w": (["handle"], "int"),
    "screen_h": (["handle"], "int"),
    "screen_take": (["handle"], "int"),         # übernehmen: die Text-Konsole hält an -> 0, -1
    "screen_release": (["handle"], "int"),
    "screen_clip": (["handle", "int", "int", "int", "int"], None),
    "screen_fill": (["handle", "int", "int", "int", "int", "int"], None),
    "screen_text": (["handle", "int", "int", "str", "int", "int"], "int"),
    "screen_show": (["handle", "int", "int", "int", "int"], "int"),
    "screen_draw": (["handle", "handle", "int", "int", "int", "int", "int", "int"], None),  # (s, l, x, y, sx, sy, b, h)
    "mouse_recv": (["handle", "ptr", "int"], "int"),   # ältestes Zeiger-Ereignis: x, y, Tasten, Rad (je 8 Bytes) -> 32 / 0
    # Etappe 20b: Terminals, Tastatur, Protokoll
    "terminal": (["handle"], "handle"),         # terminal(l): ein Terminal (eine Konsole) über der Leinwand l
    "term_push": (["handle", "int"], "int"),    # ein Zeichen in die Eingabe eines Terminals -> 0, -1 voll
    "term_redraw": (["handle"], None),          # das Terminal malt seine Leinwand neu (nach dem Laden)
    "canvas_dirty": (["handle", "ptr"], "int"), # was der Kernel auf der Leinwand geändert hat: x, y, b, h -> 32 / 0
    "console_to": (["handle", "handle"], None), # console_to(konsole, terminal): Haupt-Terminal (serielle Ein-/Ausgabe)
    "console_back": (["handle"], None),         # ... und zurück an die Text-Konsole
    "screen_log": (["handle", "handle"], None), # screen_log(s, terminal): Kernel-Meldungen auch dorthin
    "kbd_take": (["handle"], "int"),            # Tastatur übernehmen -> 0, -1
    "kbd_recv": (["handle"], "int"),            # nächstes Zeichen, -1 = keins
    "kbd_release": (["handle"], None),
}
BUILTIN_CODE = {
    "write": ["cap.call write 2", "drop"], "write_bytes": ["cap.call write 2", "drop"],
    "getc": ["cap.call getc 0"], "now": ["cap.call now 0"],
    "restrict": ["cap.restrict"], "drop": ["cap.drop"], "rights": ["cap.rights"], "kind": ["cap.type"],
    "load8": ["load8_u"], "store8": ["store8"], "load64": ["load64"], "store64": ["store64"],
    "abort": ["trap 2"],
    "open": ["cap.callh 0 2"], "wait": ["cap.call 0 0"], "status": ["cap.call 1 0"],
    "kill": ["cap.call 2 0", "drop"], "sleep": ["cap.call 1 1", "drop"],
    "programs": ["cap.call 1 0"], "program_name": ["cap.call 2 3"],
    "channel": ["chan.new"], "sender": ["cap.callh 2 0"], "recv": ["cap.call 1 2"],
    "take": ["cap.callh 1 1"], "pending": ["cap.call 3 0"], "badge": ["cap.call 5 0"],
    "handles": ["cap.call 4 0"],
    "none": ["cap.none"], "is_none": ["cap.type", "eqz"], "last_error": ["err.text"],
    "notify": ["ev.bind"], "cap_at": ["cap.at"], "slot_of": ["cap.slot"],
    "task_list": ["cap.call 0 2"],
    "revoker": ["cap.revoker"], "wrap": ["cap.wrap"], "revoke": ["cap.call 0 0"],
    "revoked": ["cap.call 1 0"],
    "disk_size": ["cap.call 0 0"], "disk_read": ["cap.call 1 3"], "disk_write": ["cap.call 2 3"],
    "slice": ["cap.callh 0 2"], "disk_flush": ["cap.call 3 0"],
    "checkpoint": ["cap.call 0 0"], "last_checkpoint": ["cap.call 1 0"],
    "hlist": ["list.new"], "hput": ["list.put"], "hget": ["cap.callh 0 1"], "hlen": ["cap.call 0 0"],
    "grow": ["mem.grow"], "mem_size": ["mem.size"],
    "bank_limit": ["cap.call 0 0"], "bank_used": ["cap.call 1 0"], "bank_sub": ["cap.callh 0 1"],
    "bank_destroy": ["cap.call 2 0"],
    "nic_mac": ["cap.call 0 0"], "nic_recv": ["cap.call 1 2"], "nic_send": ["cap.call 2 2"],
    "nic_count": ["cap.call 3 1"], "recv_for": ["cap.call 6 3"], "sends_to": ["chan.owns"],
    "canvas": ["gfx.new"], "canvas_w": ["cap.call 0 0"], "canvas_h": ["cap.call 1 0"],
    "fill": ["cap.call 2 5", "drop"], "blit": ["cap.call 3 5", "drop"], "draw_text": ["cap.call 4 6"],
    "canvas_key": ["cap.call 5 1", "drop"],
    "screen_w": ["cap.call 0 0"], "screen_h": ["cap.call 1 0"], "screen_take": ["cap.call 2 0"],
    "screen_release": ["cap.call 3 0"], "screen_clip": ["cap.call 4 4", "drop"], "screen_fill": ["cap.call 5 5", "drop"],
    "screen_text": ["cap.call 6 6"], "screen_show": ["cap.call 7 4"], "screen_draw": ["gfx.draw"],
    "mouse_recv": ["cap.call 0 2"],
    "terminal": ["cap.callh 0 0"], "term_push": ["cap.call 2 1"], "term_redraw": ["cap.call 3 0", "drop"],
    "canvas_dirty": ["cap.call 6 1"], "console_to": ["cap.slot", "cap.call 4 1", "drop"],
    "console_back": ["push 0", "push 1", "sub", "cap.call 4 1", "drop"],
    "screen_log": ["cap.slot", "cap.call 8 1", "drop"],
    "kbd_take": ["cap.call 0 0"], "kbd_recv": ["cap.call 1 0"], "kbd_release": ["cap.call 2 0", "drop"],
}
# Welche Art von Objekt erwartet eine eingebaute Funktion als erstes Argument? (T_* von unten)
# Nur für cap.call: dort bedeutet dieselbe Operationsnummer bei jedem Objekttyp etwas anderes (hlen auf
# einem Widerrufer wäre revoke, auf der Uhr now). Nicht dabei: send und hput (chan.send und list.put
# sind eigene Anweisungen und prüfen die Art selbst) und die cap.callh-Operationen open, sender, take,
# slice, hget (Operation und Anzahl der Argumente passen dort nur zu genau einem Objekttyp).
BUILTIN_KIND = {
    "write": 1, "write_bytes": 1, "getc": 1, "now": 2, "sleep": 2,
    "programs": 3, "program_name": 3,
    "wait": 5, "status": 5, "kill": 5,
    "recv": 6, "pending": 6, "badge": 6, "handles": 6,
    "task_list": 8, "revoke": 9, "revoked": 9,
    "disk_size": 10, "disk_read": 10, "disk_write": 10, "disk_flush": 10,
    "checkpoint": 11, "last_checkpoint": 11,
    "hlen": 12,
    "bank_limit": 13, "bank_used": 13, "bank_destroy": 13,
    "nic_mac": 14, "nic_recv": 14, "nic_send": 14, "nic_count": 14, "recv_for": 6,
    "canvas_w": 15, "canvas_h": 15, "fill": 15, "blit": 15, "draw_text": 15, "canvas_key": 15,
    "screen_w": 16, "screen_h": 16, "screen_take": 16, "screen_release": 16, "screen_clip": 16, "screen_fill": 16,
    "screen_text": 16, "screen_show": 16, "mouse_recv": 17,
    "term_push": 1, "term_redraw": 1, "canvas_dirty": 15, "console_to": 1, "console_back": 1, "screen_log": 16,
    "kbd_take": 18, "kbd_recv": 18, "kbd_release": 18,
}
VM_TYPE = {"int": "i", "bool": "i", "ptr": "i", "handle": "h"}
BUILTIN_CONSTS = {"R_READ": 1, "R_WRITE": 2, "R_TRANSFER": 4, "T_NONE": 0, "T_CONSOLE": 1, "T_CLOCK": 2, "T_CATALOG": 3,
                  "T_PROGRAM": 4, "T_TASK": 5, "T_CHANNEL": 6, "T_INTERRUPT": 7, "T_TASKLIST": 8,
                  "T_REVOKER": 9, "T_DISK": 10, "T_CHECKPOINT": 11, "T_HLIST": 12, "T_BANK": 13,
                  "T_NIC": 14, "T_CANVAS": 15, "T_SCREEN": 16, "T_POINTER": 17, "T_KEYBOARD": 18, "SECTOR": 512, "PAGE": 4096}

# Trap-Gründe (kernel/src/vm.c): 1 Puffer, 2 abort, 3 Text, 4 Feld/Ausschnitt, 5 Bereich a..b
TRAP_BUF, TRAP_TEXT, TRAP_ELEM, TRAP_RANGE, TRAP_KIND = 1, 3, 4, 5, 6
RET2 = "g___ret2"       # zweiter Rückgabewert (Länge), wenn eine Funktion str oder []T zurückgibt
HEAP = "g___heap"       # Etappe 17: hier beginnt der freie Teil des gewachsenen Speichers (0 = noch nie benutzt)
HEAPEND = "g___heapend" # ... und so groß war der Speicher nach dem letzten new (sonst hat grow() dazwischen gewachsen)
GROW_MAX = 16 << 20     # so groß darf ein Programmspeicher höchstens werden (kernel/include/bank.h)
# Die Hilfsfunktion für new [n]T: bytes -> Adresse (8-Byte-ausgerichtet) oder -1. Holt sich mit
# mem.grow so viele Seiten, wie fehlen — bezahlt aus der eigenen Speicherbank. Freigegeben wird
# nichts: der Speicher gehört dem Task, bis er endet. Hat das Programm zwischendurch selbst mit grow()
# Speicher geholt, gehört der ihm: dann geht es hinter dem jetzigen Ende weiter (Fund aus dem Review).
ALLOC_FN = """func __alloc (bytes: i) -> i
  local p: i
  local ende: i
  local.get bytes
  push %d
  gt_u
  if
  push -1
  return
  end
  push %s
  load64
  local.set p
  push %s
  load64
  mem.size
  ne
  if
  mem.size
  push 7
  add
  push -8
  and
  local.set p
  end
  local.get p
  local.get bytes
  add
  push 7
  add
  push -8
  and
  local.tee ende
  mem.size
  gt_u
  if
  local.get ende
  mem.size
  sub
  push 4095
  add
  push 12
  shr_u
  mem.grow
  push -1
  eq
  if
  push -1
  return
  end
  end
  push %s
  local.get ende
  store64
  push %s
  mem.size
  store64
  local.get p
endfunc
""" % (GROW_MAX, HEAP, HEAPEND, HEAP, HEAPEND)


# ============================================================ Module und Namen

class Module:
    def __init__(self, path, prefix, display):
        self.path, self.prefix, self.display = path, prefix, display
        self.syms = {}          # Name -> Sym (eigene Definitionen)
        self.imports = []       # (Modul, Token): import "x.vl";       pub-Namen direkt sichtbar
        self.aliases = {}       # Name -> Modul:  import "x.vl" as x;  nur als x.name


class Sym:
    def __init__(self, kind, node, mod):
        self.kind, self.node, self.mod = kind, node, mod
        self.name = node.name
        self.pub = getattr(node, "pub", False)
        self.mangled = mod.prefix + node.name
        self.value = None       # const: Wert
        self.ty = None          # var: Typ; struct: StructT
        self.sig = None         # fn: (Parameter, Ergebnistyp)
        self.busy = False       # gerade in Arbeit (Kreise erkennen)


class Var:
    def __init__(self, name, ty, vm_names, tok, fixed=False):
        self.name, self.ty, self.vm, self.tok = name, ty, vm_names, tok
        self.reads = 0
        self.fixed = fixed      # Schleifenvariable: nicht zuweisbar


class R:
    """Ergebnis eines Ausdrucks: ein Wert auf dem Stapel oder die Adresse eines Speicherplatzes."""

    def __init__(self, ty, place=False, ro=False):
        self.ty, self.place, self.ro = ty, place, ro


class Compiler:
    def __init__(self):
        self.modules = {}       # absoluter Pfad -> Modul
        self.loading = []       # Import-Kette (Kreise erkennen)
        self.prefixes = set()
        self.strings = {}       # Bytes -> Datenname
        self.errors = []
        self.funcs = []         # alle Funktions-Symbole in Reihenfolge
        self.globals = []       # (Datenname, Größe, Bytes oder None)
        self.fn_out = {}        # Name -> (Zeilen, aufgerufene Funktionen, benutzte Texte)
        self.uses_ret2 = False
        self.uses_alloc = False
        self.lib = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "programs", "lib")

    def err(self, tok, msg, hints=()):
        raise VLError(tok, msg, hints)

    # --- Laden ----------------------------------------------------------------
    def load(self, path, tok=None, root=False):
        ap = os.path.abspath(path)
        if ap in self.loading:
            chain = " -> ".join(os.path.basename(p) for p in self.loading[self.loading.index(ap):] + [ap])
            self.err(tok, "Import-Kreis: %s" % chain, ["ein Modul darf sich nicht (über andere) selbst importieren"])
        if ap in self.modules:
            return self.modules[ap]
        try:
            with open(ap, encoding="utf-8") as fh:
                src = fh.read()
        except OSError as e:
            self.err(tok, "kann %s nicht lesen: %s" % (path, e.strerror))
        display = os.path.relpath(ap)
        items = Parser(lex(src, display)).program()
        prefix = ""
        if not root:
            stem = re.sub(r"[^A-Za-z0-9]+", "_", os.path.splitext(os.path.basename(ap))[0]).strip("_") or "m"
            prefix, k = stem + "__", 2
            while prefix in self.prefixes:
                prefix, k = "%s%d__" % (stem, k), k + 1
            self.prefixes.add(prefix)
        m = Module(ap, prefix, display)
        self.modules[ap] = m
        self.loading.append(ap)
        for it in items:
            if it.kind == "import":
                target = os.path.join(os.path.dirname(ap), it.path)
                if not os.path.exists(target):
                    target = os.path.join(self.lib, it.path)
                if not os.path.exists(target):
                    self.err(it.atok, "import: %s nicht gefunden" % it.path,
                             ["gesucht neben %s und in programs/lib/" % display])
                sub = self.load(target, it.atok)
                if it.alias is None:
                    if all(x is not sub for x, _ in m.imports):
                        m.imports.append((sub, it.atok))
                else:
                    # Ein Modul darf wie eine eingebaute Funktion heißen (text.word neben text(p, n)):
                    # ein Modulname steht immer vor einem Punkt, eine Funktion vor einer Klammer
                    if it.alias in m.aliases or it.alias in BUILTIN_CONSTS or it.alias in m.syms:
                        self.err(it.atok, "%s ist schon vergeben" % it.alias)
                    m.aliases[it.alias] = sub
            else:
                self.declare_item(m, it)
        self.loading.pop()
        return m

    def declare_item(self, m, it):
        name = it.name
        if name in BUILTINS or name in BUILTIN_CONSTS:
            self.errors.append(VLError(it.tok, "%s ist eingebaut und kann nicht neu definiert werden" % name))
            return
        if name in m.syms:
            old = m.syms[name].node.tok
            self.errors.append(VLError(it.tok, "%s ist schon definiert" % name,
                                       ["zuerst in %s:%d" % (old.file, old.line)]))
            return
        if name in m.aliases:
            self.errors.append(VLError(it.tok, "%s ist schon der Name eines Moduls" % name))
            return
        s = Sym(it.kind, it, m)
        m.syms[name] = s
        if it.kind == "fn":
            self.funcs.append(s)

    # --- Namen auflösen ------------------------------------------------------------
    def find(self, m, name, tok):
        """Name im Modul m: eigene Definition oder pub-Name eines direkt importierten Moduls."""
        if name in m.syms:
            return m.syms[name]
        hits = [(sub, sub.syms[name]) for sub, _ in m.imports if name in sub.syms and sub.syms[name].pub]
        if len(hits) > 1:
            self.err(tok, "%s ist mehrdeutig: kommt aus %s" % (name, " und ".join(s.display for s, _ in hits)),
                     ["mit import \"...\" as x; und x.%s eindeutig machen" % name])
        return hits[0][1] if hits else None

    def find_qual(self, m, alias, name, tok):
        sub = m.aliases[alias]
        s = sub.syms.get(name)
        if s is None:
            self.err(tok, "%s (%s) hat nichts namens %s" % (alias, sub.display, name),
                     suggest(name, [n for n, x in sub.syms.items() if x.pub]))
        if not s.pub:
            self.err(tok, "%s.%s ist nicht öffentlich" % (alias, name),
                     ["in %s mit pub markieren, wenn es von außen sichtbar sein soll" % sub.display])
        return s

    def hidden_hint(self, m, name):
        for sub, _ in m.imports:
            if name in sub.syms and not sub.syms[name].pub:
                return ["%s gibt es in %s, aber nicht als pub" % (name, sub.display)]
        return []

    def known_names(self, m):
        names = list(m.syms) + list(BUILTINS) + list(BUILTIN_CONSTS) + list(m.aliases)
        for sub, _ in m.imports:
            names += [n for n, s in sub.syms.items() if s.pub]
        if hasattr(self, "scopes"):
            for sc in self.scopes:
                names += list(sc)
        return names

    def check_clashes(self):
        """Eigene Definitionen dürfen keine pub-Namen der direkt importierten Module verdecken."""
        for m in self.modules.values():
            for alias in m.aliases:
                for sub, itok in m.imports:
                    if alias in sub.syms and sub.syms[alias].pub:
                        self.errors.append(VLError(itok, "Modulname %s gibt es schon in %s" % (alias, sub.display)))
            for name, s in m.syms.items():
                for sub, itok in m.imports:
                    if name in sub.syms and sub.syms[name].pub:
                        self.errors.append(VLError(s.node.tok, "%s gibt es schon in %s (importiert in Zeile %d)" % (
                            name, sub.display, itok.line), ["VL erlaubt kein Überdecken von Namen — umbenennen"]))

    # --- Konstanten und Typen -----------------------------------------------------
    def guarded(self, s, fn):
        """Konstante, Struktur oder var auflösen; scheitert es, ist das Symbol kaputt und meldet sich nur einmal."""
        if getattr(s, "broken", False):
            raise Silent()
        try:
            return fn()
        except VLError:
            s.broken = True
            s.busy = False
            raise

    def const_sym(self, s):
        return self.guarded(s, lambda: self._const_sym(s))

    def struct_of(self, s):
        return self.guarded(s, lambda: self._struct_of(s))

    def var_sym(self, s):
        return self.guarded(s, lambda: self._var_sym(s))

    def _const_sym(self, s):
        if s.value is None:
            if s.busy:
                self.err(s.node.tok, "Konstante %s hängt von sich selbst ab" % s.name)
            s.busy = True
            if s.node.type.kind != "tprim" or s.node.type.name != "int":
                self.err(s.node.tok, "Konstanten sind vom Typ int")
            s.value = self.const_eval(s.node.value, s.mod)
            s.busy = False
        return s.value

    def const_eval(self, e, m):
        if e.kind == "num":
            return e.value
        if e.kind == "var":
            if e.name in BUILTIN_CONSTS:
                return BUILTIN_CONSTS[e.name]
            s = self.find(m, e.name, e.tok)
            if s is not None and s.kind == "const":
                return self.const_sym(s)
        if e.kind == "field" and e.base.kind == "var" and e.base.name in m.aliases:
            s = self.find_qual(m, e.base.name, e.name, e.tok)
            if s.kind == "const":
                return self.const_sym(s)
        if e.kind == "neg":
            return -self.const_eval(e.e, m)
        if e.kind == "bin" and e.op in ("+", "-", "*", "/", "%", "<<", ">>", "&", "|", "^"):
            a, b = self.const_eval(e.l, m), self.const_eval(e.r, m)
            if e.op in "/%" and b == 0:
                self.err(e.tok, "Division durch 0 in einer Konstanten")
            if e.op in ("<<", ">>") and not 0 <= b < 64:
                self.err(e.tok, "Schiebeweite muss 0..63 sein")
            v = {"+": lambda: a + b, "-": lambda: a - b, "*": lambda: a * b, "/": lambda: int(a / b),
                 "%": lambda: a - int(a / b) * b, "<<": lambda: a << b, ">>": lambda: a >> b,
                 "&": lambda: a & b, "|": lambda: a | b, "^": lambda: a ^ b}[e.op]()
            if not -(1 << 63) <= v < (1 << 63):
                self.err(e.tok, "Konstante passt nicht in 64 Bit")
            return v
        self.err(e.tok, "Konstante muss aus Zahlen und anderen Konstanten berechenbar sein")

    def const_value_of(self, e):
        """Ist e eine feste Zahl (für Grenzprüfungen zur Übersetzungszeit)? Sonst None."""
        if e.kind == "num":
            return e.value
        if e.kind == "var" and self.lookup(e.name) is None:
            if e.name in BUILTIN_CONSTS:
                return BUILTIN_CONSTS[e.name]
            s = self.find(self.mod, e.name, e.tok)
            if s is not None and s.kind == "const":
                return self.const_sym(s)
        return None

    def _struct_of(self, s):
        if s.ty is None:
            s.ty = StructT(s.name if s.mod.prefix == "" else "%s.%s" % (s.mod.display, s.name), s)
        st = s.ty
        if st.state == "fertig":
            return st
        if st.state == "wird gebaut":
            self.err(s.node.tok, "Struktur %s enthält sich selbst" % s.name,
                     ["über einen Verweis geht es auch nicht: Verweise gibt es nur in Variablen, nicht im Speicher"])
        st.state = "wird gebaut"
        off, align = 0, 1
        if not s.node.fields:
            self.err(s.node.tok, "Struktur %s hat keine Felder" % s.name)
        for fname, fte, ftok in s.node.fields:
            if fname in st.fields:
                self.err(ftok, "Feld %s gibt es in %s schon" % (fname, s.name))
            ft = self.rtype(fte, s.mod)
            if not is_mem(ft):
                self.err(ftok, "%s: ein Feld kann kein %s sein" % (fname, ft), [self.mem_hint(ft)])
            a = align_of(ft)
            off = (off + a - 1) // a * a
            st.fields[fname] = (ft, off)
            st.order.append(fname)
            off += size_of(ft)
            align = max(align, a)
        st.size = (off + align - 1) // align * align
        st.align = align
        st.state = "fertig"
        return st

    def mem_hint(self, t):
        if t == HANDLE:
            return "Handles können nicht im Speicher stehen (sie wären sonst fälschbar) — dafür gibt es Handle-Listen (hlist)"
        if t == STR or isinstance(t, Slice):
            return "Texte und Ausschnitte zeigen auf Speicher — im Speicher selbst nimmt man ein Feld [N]byte"
        if isinstance(t, RefT):
            return "Verweise gibt es nur in Variablen und Parametern"
        if t == PTR:
            return "ein ptr entsteht nie aus einer Zahl — im Speicher stünde er als Zahl"
        return "im Speicher: int, bool, byte, Felder [N]T und Strukturen"

    def rtype(self, te, m):
        if te.kind == "tprim":
            return PRIMS[te.name]
        if te.kind == "tarr":
            n = self.const_eval(te.size, m)
            if n <= 0:
                self.err(te.tok, "Feldgröße muss positiv sein (ist %d)" % n)
            elem = self.rtype(te.elem, m)
            if not is_mem(elem):
                self.err(te.tok, "Feld aus %s geht nicht" % elem, [self.mem_hint(elem)])
            if n * size_of(elem) > 1 << 20:
                self.err(te.tok, "Feld ist größer als der ganze Programmspeicher (1 MiB)")
            return Arr(elem, n)
        if te.kind == "tslice":
            elem = self.rtype(te.elem, m)
            if not is_mem(elem):
                self.err(te.tok, "Ausschnitt aus %s geht nicht" % elem, [self.mem_hint(elem)])
            return Slice(elem)
        if te.kind == "tref":
            target = self.rtype(te.target, m)
            if not isinstance(target, StructT):
                self.err(te.tok, "Verweise (&) gibt es nur auf Strukturen, nicht auf %s" % target,
                         ["für Felder nimmt man einen Ausschnitt []T"])
            return RefT(target)
        if te.kind == "tname":
            if te.mod is not None:
                if te.mod not in m.aliases:
                    self.err(te.tok, "%s ist kein Modul" % te.mod)
                s = self.find_qual(m, te.mod, te.name, te.tok)
            else:
                s = self.find(m, te.name, te.tok)
            if s is None or s.kind != "struct":
                if s is None:
                    self.err(te.tok, "unbekannter Typ %s" % te.name,
                             suggest(te.name, list(PRIMS) + [n for n, x in m.syms.items() if x.kind == "struct"])
                             + self.hidden_hint(m, te.name))
                self.err(te.tok, "%s ist kein Typ" % te.name)
            return self.struct_of(s)
        raise AssertionError(te.kind)

    def value_type(self, te, m, what):
        t = self.rtype(te, m)
        if not is_value(t):
            hint = {BYTE: "byte gibt es nur im Speicher; als Wert ist es ein int"}.get(t)
            if isinstance(t, (Arr, StructT)):
                hint = ("Felder und Strukturen liegen im Programmspeicher: var außerhalb von Funktionen "
                        "— hier nimmt man %s" % ("einen Verweis &%s" % t if isinstance(t, StructT)
                                                  else "einen Ausschnitt []%s" % t.elem))
            self.err(te.tok, "%s kann nicht vom Typ %s sein" % (what, t), [hint] if hint else [])
        return t

    def _var_sym(self, s):
        if s.ty is None:
            if s.busy:
                self.err(s.node.tok, "var %s hängt von sich selbst ab" % s.name)
            s.busy = True
            t = self.rtype(s.node.type, s.mod)
            s.busy = False
            if not is_mem(t):
                self.err(s.node.tok, "var %s: %s kann nicht im Speicher stehen" % (s.name, t), [self.mem_hint(t)])
            s.ty = t
        return s.ty

    def sig_of(self, s):
        if s.sig is None:
            f, m = s.node, s.mod
            params = []
            for pn, pte, ptok in f.params:
                params.append((pn, self.value_type(pte, m, "Parameter %s" % pn), ptok))
            ret = None
            if f.ret is not None:
                ret = self.value_type(f.ret, m, "Ergebnis von %s" % f.name)
            s.sig = (params, ret)
        return s.sig

    def string(self, b):
        if b not in self.strings:
            self.strings[b] = "s%d" % len(self.strings)
        self.cur_strings.add(self.strings[b])
        return self.strings[b]

    # --- Programm ----------------------------------------------------------
    def compile(self, path):
        root = self.load(path, root=True)
        self.check_clashes()
        # Globale Daten: Puffer und var (mit Nullen gefüllt oder mit festem Anfangswert)
        for m in self.modules.values():
            for s in m.syms.values():
                try:
                    self.global_item(s)
                except Silent:
                    pass
                except VLError as e:
                    self.errors.append(e)
        total = 16 + sum((size + 7) // 8 * 8 for _, size, _ in self.globals)
        if total > 1 << 20 and not self.errors:
            self.errors.append(VLError(None, "Puffer und var brauchen zusammen %d Bytes — ein Programm hat höchstens "
                                             "1 MiB (1048576) Speicher" % total))
        main = root.syms.get("main")
        if main is None or main.kind != "fn":
            self.errors.append(VLError(None, "keine Funktion main in %s" % root.display))
        else:
            if main.node.params or main.node.ret is None or main.node.ret.kind != "tprim" or main.node.ret.name != "int":
                self.errors.append(VLError(main.node.tok, "main muss fn main() -> int sein"))
        for s in self.funcs:
            if len(self.errors) >= MAX_ERRORS:
                break
            try:
                self.fn_out[s.mangled] = self.function(s)
            except Silent:
                pass
            except VLError as e:
                self.errors.append(e)
        if self.errors:
            raise VLErrors(self.errors)
        # Nur, was von main aus erreichbar ist (Bibliotheken bringen viele Funktionen mit)
        live, todo = [], ["main"]
        while todo:
            n = todo.pop()
            if n in live:
                continue
            live.append(n)
            todo += sorted(self.fn_out[n][1])
        used = set()
        for n in live:
            used |= self.fn_out[n][2]
        out = ["; erzeugt von vlc.py"]
        for name, size, init in self.globals:
            if init is None:
                out.append("data %s zero %d" % (name, size))
            else:
                out.append('data %s "%s"' % (name, "".join("\\x%02x" % c for c in init)))
        if self.uses_ret2:
            out.append("data %s zero 8" % RET2)
        if self.uses_alloc:
            out.append("data %s zero 8" % HEAP)
            out.append("data %s zero 8" % HEAPEND)
        for b, name in self.strings.items():
            if name in used:
                out.append('data %s "%s"' % (name, "".join(
                    chr(c) if 0x20 <= c < 0x7F and chr(c) not in '"\\' else "\\x%02x" % c for c in b)))
        body = [ALLOC_FN] if self.uses_alloc else []
        for s in self.funcs:
            if s.mangled in live:
                body += self.fn_out[s.mangled][0]
        if len(live) > 256:
            raise VLErrors([VLError(None, "zu viele Funktionen (%d, höchstens 256)" % len(live))])
        return "\n".join(out + body) + "\n"

    def global_item(self, s):
        if s.kind == "buf":
            self.globals.append(("b_" + s.mangled, s.node.size, None))
        elif s.kind == "const":
            self.const_sym(s)
        elif s.kind == "struct":
            self.struct_of(s)
        elif s.kind == "var":
            t = self.var_sym(s)
            init = None
            if s.node.init is not None:
                e = s.node.init
                if t == BOOL and e.kind == "bool":
                    v = e.value
                elif t == INT:
                    v = self.const_eval(e, s.mod)
                elif t == BOOL:
                    self.err(e.tok, "Anfangswert einer var vom Typ bool ist true oder false")
                else:
                    self.err(e.tok, "Anfangswert gibt es nur für var vom Typ int (feste Zahl) und bool",
                             ["Felder und Strukturen beginnen mit Nullen"])
                init = (v & ((1 << 64) - 1)).to_bytes(8, "little")
            self.globals.append(("g_" + s.mangled, size_of(t), init))

    # --- Funktionen --------------------------------------------------------
    def function(self, s):
        f = s.node
        self.mod, self.f, self.fsym = s.mod, f, s
        params, self.ret = self.sig_of(s)
        self.scopes = [{}]
        self.locals = []        # (vm-name, vm-typ) — alle Locals der Funktion
        self.code = []
        self.temps = 0
        self.free_temps = []    # Temporäre, die eine fertige Anweisung zurückgegeben hat
        self.used_temps = []    # gerade benutzte (gestapelt: verschachtelte Anweisungen geben nur ihre zurück)
        self.vnames = 0         # zählt nur hoch: jede neue Variable bekommt einen eigenen Namen in der VM
        self.free_vars = {"i": [], "h": []}     # Locals aus geschlossenen Blöcken, nach VM-Typ
        self.loops = []         # Sprungmarken (break, continue)
        self.labels = 0
        self.cur_calls, self.cur_strings = set(), set()
        vparams = []
        for (pn, pty, ptok) in params:
            v = self.declare(pn, pty, ptok, param=True)
            vparams += ["%s: %s" % (n, t) for n, t in zip(v.vm, vm_slots(pty))]
        ends = self.block(f.body, new_scope=False)
        if self.ret is not None and not ends:
            self.err(f.end, "Funktion %s: nicht jeder Weg endet mit return" % f.name,
                     ["am Ende fehlt return ...;"])
        self.check_unused(self.scopes.pop())
        rvm = ""
        if self.ret is not None:
            rvm = " -> " + vm_slots(self.ret)[0]
        head = "func %s (%s)%s" % (s.mangled, ", ".join(vparams), rvm)
        lines = [head] + ["  local %s: %s" % (n, t) for n, t in self.locals] + ["  " + c for c in self.code]
        if self.ret is not None and self.code and self.code[-1] not in ("return", "unreachable") \
                and not self.code[-1].startswith("trap"):
            lines.append("  unreachable")   # Verifier: hier kommt man nie an (alle Wege enden mit return)
        return lines + ["endfunc", ""], self.cur_calls, self.cur_strings

    def declare(self, name, ty, tok, param=False, fixed=False):
        for sc in self.scopes:
            if name in sc:
                old = sc[name].tok
                self.err(tok, "%s gibt es hier schon — VL erlaubt kein Überdecken von Namen" % name,
                         ["zuerst in Zeile %d" % old.line])
        if name in BUILTINS or name in BUILTIN_CONSTS:
            self.err(tok, "%s ist eingebaut — bitte einen anderen Namen wählen" % name)
        if self.find(self.mod, name, tok) is not None or name in self.mod.aliases:
            self.err(tok, "%s ist schon eine Konstante, ein Puffer, eine var, Struktur, Funktion oder ein Modul" % name)
        base = "v%d_%s" % (self.vnames, name)
        self.vnames += 1
        slots = vm_slots(ty)
        vm = [base + "_p", base + "_n"] if is_text(ty) else [base]
        if not param:
            # Ein Block ist zu Ende: seine Locals nimmt die nächste Variable (let setzt sie immer)
            vm = [self.free_vars[t].pop() if self.free_vars[t] else n for n, t in zip(vm, slots)]
            for n, t in zip(vm, slots):
                if (n, t) not in self.locals:
                    self.locals.append((n, t))
        v = Var(name, ty, vm, tok, fixed)
        v.param = param
        self.scopes[-1][name] = v
        return v

    def check_unused(self, scope):
        for v in scope.values():
            if v.reads == 0 and not v.name.startswith("_"):
                self.err(v.tok, "%s wird nie gelesen (entfernen oder _%s nennen)" % (v.name, v.name))
            if not v.param:
                for n, t in zip(v.vm, vm_slots(v.ty)):
                    self.free_vars[t].append(n)

    def lookup(self, name, tok=None):
        for sc in reversed(self.scopes):
            if name in sc:
                return sc[name]
        return None

    def temp(self):
        if self.free_temps:
            n = self.free_temps.pop()
        else:
            n = "t%d" % self.temps
            self.temps += 1
            self.locals.append((n, "i"))
        self.used_temps.append(n)
        return n

    def temp_h(self):
        """Handle-Temporäres für die Art-Prüfung (eins pro Funktion reicht: dazwischen wird nichts ausgewertet)."""
        n = "th"
        if (n, "h") not in self.locals:
            self.locals.append((n, "h"))
        return n

    def temp_k(self):
        """Zahl-Temporäres für die Art-Prüfung (lebt nur innerhalb dieser paar Anweisungen)."""
        if ("tk", "i") not in self.locals:
            self.locals.append(("tk", "i"))
        return "tk"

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
            mark = len(self.used_temps)
            ends = self.stmt(s)
            # Temporäre leben nur innerhalb ihrer Anweisung (die Grenze einer for-Schleife lebt so lange
            # wie die ganze Schleife: deren Anweisung endet erst danach)
            self.free_temps += self.used_temps[mark:]
            del self.used_temps[mark:]
        if new_scope:
            self.check_unused(self.scopes.pop())
        return ends

    def stmt(self, s):
        k = s.kind
        if k == "let":
            ty = self.value_type(s.type, self.mod, "Variable %s" % s.name)
            got = self.rvalue(s.value)
            self.want(s.value, got, ty)
            v = self.declare(s.name, ty, s.tok)
            for n in reversed(v.vm):
                self.emit("local.set " + n)
            return False
        if k in ("assign", "opassign"):
            self.assign(s)
            return False
        if k == "discard":
            ty = self.rvalue(s.value)
            if ty is None:
                self.err(s.tok, "_ = ... braucht einen Wert (%s hat kein Ergebnis)" % getattr(s.value, "name", "das"))
            for _ in vm_slots(ty):
                self.emit("drop")
            return False
        if k == "exprstmt":
            ty = self.rvalue(s.value)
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
        if k == "for":
            # for i in a..b { ... }   i läuft von a bis b-1; b wird einmal am Anfang ausgewertet
            self.want(s.lo, self.rvalue(s.lo), INT)
            self.want(s.hi, self.rvalue(s.hi), INT)
            self.scopes.append({})
            v = self.declare(s.name, INT, s.ntok, fixed=True)
            stop = self.temp()
            self.emit("local.set " + stop, "local.set " + v.vm[0])
            brk, head, cont = self.label("aus"), self.label("kopf"), self.label("weiter")
            self.emit("block " + brk, "loop " + head,
                      "local.get " + v.vm[0], "local.get " + stop, "ge_s", "br_if " + brk,
                      "block " + cont)
            self.loops.append((brk, cont))
            self.block(s.body)
            self.loops.pop()
            self.emit("end", "local.get " + v.vm[0], "push 1", "add", "local.set " + v.vm[0],
                      "br " + head, "end", "end")
            self.check_unused(self.scopes.pop())
            return False
        if k in ("break", "continue"):
            if not self.loops:
                self.err(s.tok, "%s außerhalb einer Schleife" % k)
            self.emit("br " + self.loops[-1][0 if k == "break" else 1])
            return True
        if k == "return":
            if self.ret is None:
                if s.value is not None:
                    self.err(s.tok, "%s hat kein Ergebnis — return ohne Wert" % self.f.name)
            else:
                if s.value is None:
                    self.err(s.tok, "%s muss ein %s zurückgeben" % (self.f.name, self.ret))
                self.want(s.value, self.rvalue(s.value), self.ret)
                if is_text(self.ret):
                    # Zwei Werte, aber die VM kennt nur ein Ergebnis: die Länge geht über einen
                    # versteckten Platz im Speicher (ein Task läuft nie parallel zu sich selbst)
                    t = self.temp()
                    self.uses_ret2 = True
                    self.emit("local.set " + t, "push " + RET2, "local.get " + t, "store64")
            self.emit("return")
            return True
        raise AssertionError(k)

    def assign(self, s):
        tgt = s.target
        if tgt.kind == "var":
            v = self.lookup(tgt.name)
            if v is not None:
                if v.fixed:
                    self.err(tgt.tok, "%s ist die Variable der for-Schleife und kann nicht geändert werden" % v.name)
                if s.kind == "opassign":
                    if v.ty not in (INT, PTR):
                        self.err(s.tok, "%s= braucht int (oder ptr), %s ist %s" % (s.op, v.name, v.ty))
                    v.reads += 1
                    self.emit("local.get " + v.vm[0])
                    self.want(s.value, self.rvalue(s.value), INT)
                    self.emit("add" if s.op == "+" else "sub", "local.set " + v.vm[0])
                    return
                self.want(s.value, self.rvalue(s.value), v.ty)
                for n in reversed(v.vm):
                    self.emit("local.set " + n)
                return
            sym = self.find(self.mod, tgt.name, tgt.tok)
            if sym is not None and sym.kind != "var":
                self.err(tgt.tok, "%s ist %s und kann nicht zugewiesen werden" % (tgt.name, {
                    "const": "eine Konstante", "buf": "ein Puffer (Elemente: %s[i] = ...)" % tgt.name,
                    "fn": "eine Funktion", "struct": "eine Struktur"}[sym.kind]))
            if sym is None and tgt.name in BUILTIN_CONSTS:
                self.err(tgt.tok, "%s ist eine Konstante und kann nicht zugewiesen werden" % tgt.name)
        r = self.expr(tgt)
        if not r.place:
            self.err(tgt.tok, "hier kann man nichts zuweisen")
        if r.ro:
            self.err(s.tok, "Texte (str) sind unveränderlich — zum Ändern ein Feld [N]byte oder einen Puffer nehmen")
        if r.ty not in (INT, BOOL, BYTE):
            self.err(s.tok, "%s kann man nicht als Ganzes zuweisen — Feld für Feld (oder mit einer Schleife)" % r.ty)
        want = INT if r.ty == BYTE else r.ty
        if s.kind == "opassign":
            if want != INT:
                self.err(s.tok, "%s= braucht int, nicht %s" % (s.op, r.ty))
            self.emit("dup", self.load_op(r.ty))
            self.want(s.value, self.rvalue(s.value), INT)
            self.emit("add" if s.op == "+" else "sub")
        else:
            self.want(s.value, self.rvalue(s.value), want)
        self.emit(self.store_op(r.ty))

    @staticmethod
    def load_op(t):
        return "load8_u" if t == BYTE else "load64"

    @staticmethod
    def store_op(t):
        return "store8" if t == BYTE else "store64"

    def want(self, e, got, expected):
        if got != expected:
            hints = []
            if expected == STR and isinstance(got, Slice) and got.elem == BYTE:
                hints.append("text(b) macht aus einem []byte einen str")
            if isinstance(expected, Slice) and isinstance(got, Arr):
                hints.append("x[..] macht aus einem Feld einen Ausschnitt")
            if isinstance(expected, RefT) and isinstance(got, StructT):
                hints.append("&x ist ein Verweis auf die Struktur x")
            if expected == BOOL and got == INT:
                hints.append("VL wandelt nicht still um: Vergleich hinschreiben, z. B. x != 0")
            self.err(e.tok, "erwartet %s, ist aber %s" % (expected, got or "nichts"), hints)

    def cond(self, e):
        self.want(e, self.rvalue(e), BOOL)

    def bounds(self, sym, idx):
        """Puffer-Index prüfen (0 <= i < Größe, sonst Abbruch) und die Adresse auf den Stapel legen."""
        size = sym.node.size
        k = self.const_value_of(idx)
        if k is not None:
            if not 0 <= k < size:
                self.err(idx.tok, "Index %d liegt außerhalb von %s (0..%d)" % (k, sym.name, size - 1))
            self.emit("push b_" + sym.mangled, "push %d" % k, "add")
            return
        self.want(idx, self.rvalue(idx), INT)
        t = self.temp()
        self.emit("local.tee " + t, "push %d" % size, "lt_u", "eqz",
                  "if", "trap %d" % TRAP_BUF, "end",               # i < 0 ist als vorzeichenlose Zahl riesig
                  "push b_" + sym.mangled, "local.get " + t, "add")

    # --- Ausdrücke ------------------------------------------------------------
    def rvalue(self, e):
        """Ausdruck als Wert (Speicherplätze werden gelesen). Rückgabe: Typ (None = kein Ergebnis)."""
        r = self.expr(e)
        if not r.place:
            return r.ty
        if r.ty in (INT, BOOL, BYTE):
            self.emit(self.load_op(r.ty))
            return INT if r.ty == BYTE else r.ty
        if isinstance(r.ty, StructT):
            self.err(e.tok, "eine Struktur ist kein Wert", ["&x ist ein Verweis darauf, x.feld ein Feld daraus"])
        self.err(e.tok, "ein Feld ist kein Wert", ["x[i] ist ein Element, x[..] ein Ausschnitt, len(x) die Länge"])

    def buf_sym(self, e):
        if e.kind == "var" and self.lookup(e.name) is None:
            s = self.find(self.mod, e.name, e.tok)
            if s is not None and s.kind == "buf":
                return s
        if e.kind == "field" and e.base.kind == "var" and self.lookup(e.base.name) is None \
                and e.base.name in self.mod.aliases:
            s = self.find_qual(self.mod, e.base.name, e.name, e.tok)
            if s.kind == "buf":
                return s
        return None

    def local_text(self, e):
        """Ist e eine lokale Variable vom Typ str oder []T? Dann (Var, Elementtyp)."""
        if e.kind == "var":
            v = self.lookup(e.name)
            if v is not None and is_text(v.ty):
                v.reads += 1
                return v
        return None

    def sym_value(self, s, tok):
        if s.kind == "const":
            self.emit("push %d" % self.const_sym(s))
            return R(INT)
        if s.kind == "buf":
            self.emit("push b_" + s.mangled)
            return R(PTR)
        if s.kind == "var":
            t = self.var_sym(s)
            self.emit("push g_" + s.mangled)
            return R(t, place=True)
        if s.kind == "fn":
            self.err(tok, "%s ist eine Funktion — aufrufen mit %s(...)" % (s.name, s.name))
        self.err(tok, "%s ist eine Struktur (ein Typ), kein Wert" % s.name,
                 ["var x: %s; legt eine an" % s.name])

    def expr(self, e):
        k = e.kind
        if k == "num":
            self.emit("push %d" % e.value)
            return R(INT)
        if k == "bool":
            self.emit("push %d" % e.value)
            return R(BOOL)
        if k == "strlit":
            n = self.string(e.value)
            self.emit("push " + n, "push %d" % len(e.value))
            return R(STR)
        if k == "var":
            v = self.lookup(e.name)
            if v is not None:
                v.reads += 1
                for n in v.vm:
                    self.emit("local.get " + n)
                return R(v.ty)
            if e.name in BUILTIN_CONSTS:
                self.emit("push %d" % BUILTIN_CONSTS[e.name])
                return R(INT)
            s = self.find(self.mod, e.name, e.tok)
            if s is not None:
                return self.sym_value(s, e.tok)
            if e.name in self.mod.aliases:
                self.err(e.tok, "%s ist ein Modul — %s.name benutzt etwas daraus" % (e.name, e.name))
            if e.name in BUILTINS:
                self.err(e.tok, "%s ist eine eingebaute Funktion — aufrufen mit %s(...)" % (e.name, e.name))
            self.err(e.tok, "unbekannter Name %s" % e.name,
                     suggest(e.name, self.known_names(self.mod)) + self.hidden_hint(self.mod, e.name))
        if k == "neg":
            self.emit("push 0")
            self.want(e.e, self.rvalue(e.e), INT)
            self.emit("sub")
            return R(INT)
        if k == "not":
            self.want(e.e, self.rvalue(e.e), BOOL)
            self.emit("eqz")
            return R(BOOL)
        if k == "bin":
            return R(self.binary(e))
        if k == "index":
            return self.index(e)
        if k == "slice":
            return self.slice_(e)
        if k == "field":
            return self.field(e)
        if k == "addr_of":
            r = self.expr(e.e)
            if not r.place:
                self.err(e.tok, "& braucht einen Speicherplatz (var, Element, Strukturfeld)")
            if isinstance(r.ty, StructT):
                return R(RefT(r.ty))
            if isinstance(r.ty, Arr):
                self.err(e.tok, "Verweise (&) gibt es nur auf Strukturen", ["x[..] ist ein Ausschnitt des ganzen Feldes"])
            self.err(e.tok, "Verweise (&) gibt es nur auf Strukturen, nicht auf %s" % r.ty)
        if k == "call":
            return R(self.call(e))
        if k == "new":
            elem = self.rtype(e.elem, self.mod)
            if not is_mem(elem):
                self.err(e.elem.tok, "new [n]%s geht nicht" % elem, [self.mem_hint(elem)])
            size = size_of(elem)
            self.want(e.count, self.rvalue(e.count), INT)
            tn, tp = self.temp(), self.temp()
            self.uses_alloc = True
            # zu viele (oder negativ) -> wie "kein Platz": Ausschnitt der Länge 0
            self.emit("local.tee " + tn, "push %d" % (GROW_MAX // size), "gt_u",
                      "if -> i", "push -1", "else", "local.get " + tn, "push %d" % size, "mul", "call __alloc", "end",
                      "local.tee " + tp, "push -1", "eq", "if -> i", "push 0", "else", "local.get " + tp, "end",
                      "local.get " + tp, "push -1", "eq", "if -> i", "push 0", "else", "local.get " + tn, "end")
            return R(Slice(elem))
        raise AssertionError(k)

    def index(self, e):
        b = e.base
        bs = self.buf_sym(b)
        if bs is not None:                  # alter Byte-Puffer: buf name[N]
            self.bounds(bs, e.idx)
            return R(BYTE, place=True)
        v = self.local_text(b)
        if v is not None:                   # Text oder Ausschnitt in einer Variablen: direkt über ihre Locals
            self.elem_addr(["local.get " + v.vm[0]], ["local.get " + v.vm[1]], elem_of(v.ty), e.idx,
                           TRAP_TEXT if v.ty == STR else TRAP_ELEM)
            return R(elem_of(v.ty), place=True, ro=v.ty == STR)
        r = self.expr(b)
        if r.place and isinstance(r.ty, Arr):
            stride = size_of(r.ty.elem)
            k = self.const_value_of(e.idx)
            if k is not None:
                if not 0 <= k < r.ty.n:
                    self.err(e.idx.tok, "Index %d liegt außerhalb von %s (0..%d)" % (k, r.ty, r.ty.n - 1))
                if k:
                    self.emit("push %d" % (k * stride), "add")
                return R(r.ty.elem, place=True, ro=r.ro)
            self.want(e.idx, self.rvalue(e.idx), INT)
            t = self.temp()
            self.emit("local.tee " + t, "push %d" % r.ty.n, "lt_u", "eqz", "if", "trap %d" % TRAP_ELEM, "end",
                      "local.get " + t)
            if stride != 1:
                self.emit("push %d" % stride, "mul")
            self.emit("add")
            return R(r.ty.elem, place=True, ro=r.ro)
        if not r.place and is_text(r.ty):
            tp, tn = self.temp(), self.temp()
            self.emit("local.set " + tn, "local.set " + tp)
            self.elem_addr(["local.get " + tp], ["local.get " + tn], elem_of(r.ty), e.idx,
                           TRAP_TEXT if r.ty == STR else TRAP_ELEM)
            return R(elem_of(r.ty), place=True, ro=r.ty == STR)
        if isinstance(r.ty, StructT):
            self.err(e.tok, "[] auf einer Struktur — Felder holt man mit .name")
        self.err(e.tok, "[] geht nur auf Feldern [N]T, Ausschnitten []T, Texten und Puffern, nicht auf %s" % (
            r.ty or "nichts"))

    def elem_addr(self, p, n, elem, idx, trapno):
        """Adresse von Element idx eines Ausschnitts (p, n) — mit Prüfung 0 <= idx < n."""
        self.want(idx, self.rvalue(idx), INT)
        t = self.temp()
        self.emit("local.tee " + t, *n, "lt_u", "eqz", "if", "trap %d" % trapno, "end", *p, "local.get " + t)
        stride = size_of(elem)
        if stride != 1:
            self.emit("push %d" % stride, "mul")
        self.emit("add")

    def slice_(self, e):
        """x[a..b], x[..b], x[a..], x[..] — Ausschnitt (Adresse, Länge), geprüft: 0 <= a <= b <= len(x)."""
        b = e.base
        bs = self.buf_sym(b)
        v = None if bs is not None else self.local_text(b)
        if bs is not None:
            p, n, nconst, elem, res = ["push b_" + bs.mangled], ["push %d" % bs.node.size], bs.node.size, BYTE, Slice(BYTE)
        elif v is not None:
            p, n, nconst, elem = ["local.get " + v.vm[0]], ["local.get " + v.vm[1]], None, elem_of(v.ty)
            res = v.ty
        else:
            r = self.expr(b)
            if r.place and isinstance(r.ty, Arr):
                tp = self.temp()
                self.emit("local.set " + tp)
                p, n, nconst, elem, res = ["local.get " + tp], ["push %d" % r.ty.n], r.ty.n, r.ty.elem, Slice(r.ty.elem)
            elif not r.place and is_text(r.ty):
                tp, tn = self.temp(), self.temp()
                self.emit("local.set " + tn, "local.set " + tp)
                p, n, nconst, elem, res = ["local.get " + tp], ["local.get " + tn], None, elem_of(r.ty), r.ty
            else:
                self.err(e.tok, "[a..b] geht nur auf Feldern, Ausschnitten, Texten und Puffern, nicht auf %s" % (
                    r.ty or "nichts"))
        stride = size_of(elem)
        klo = 0 if e.lo is None else self.const_value_of(e.lo)
        khi = nconst if e.hi is None else self.const_value_of(e.hi)
        if klo is not None and khi is not None and nconst is not None:
            if not 0 <= klo <= khi <= nconst:
                self.err(e.tok, "Bereich %d..%d liegt nicht in 0..%d" % (klo, khi, nconst))
            self.emit(*p)
            if klo:
                self.emit("push %d" % (klo * stride), "add")
            self.emit("push %d" % (khi - klo))
            return R(res)
        if e.lo is None:
            lo = ["push 0"]
        else:
            self.want(e.lo, self.rvalue(e.lo), INT)
            tl = self.temp()
            self.emit("local.set " + tl)
            lo = ["local.get " + tl]
        if e.hi is None:
            hi = n
        else:
            self.want(e.hi, self.rvalue(e.hi), INT)
            th = self.temp()
            self.emit("local.set " + th)
            hi = ["local.get " + th]
        # a > b oder b > len (vorzeichenlos: negative Zahlen sind riesig) -> Abbruch
        self.emit(*lo, *hi, "gt_u", *hi, *n, "gt_u", "or", "if", "trap %d" % TRAP_RANGE, "end")
        self.emit(*p, *lo)
        if stride != 1:
            self.emit("push %d" % stride, "mul")
        self.emit("add", *hi, *lo, "sub")
        return R(res)

    def field(self, e):
        b = e.base
        if b.kind == "var" and self.lookup(b.name) is None and b.name in self.mod.aliases:
            return self.sym_value(self.find_qual(self.mod, b.name, e.name, e.tok), e.tok)
        r = self.expr(b)
        if r.place and isinstance(r.ty, StructT):
            st, ro = r.ty, r.ro
        elif not r.place and isinstance(r.ty, RefT):
            st, ro = r.ty.target, False
        else:
            hint = []
            if b.kind == "var" and self.lookup(b.name) is None and self.find(self.mod, b.name, b.tok) is None:
                hint = ["%s ist kein Modul (import \"...\" as %s;)" % (b.name, b.name)]
            self.err(e.tok, ".%s: nur Strukturen haben Felder (das hier ist %s)" % (e.name, r.ty or "nichts"), hint)
        if e.name not in st.fields:
            self.err(e.tok, "Struktur %s hat kein Feld %s" % (st, e.name),
                     suggest(e.name, st.order) + ["Felder: " + ", ".join(st.order)])
        ft, off = st.fields[e.name]
        if off:
            self.emit("push %d" % off, "add")
        return R(ft, place=True, ro=ro)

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
            return BOOL
        lt = self.rvalue(e.l)
        rt = self.rvalue(e.r)
        if op in ("==", "!="):
            if lt != rt or not (lt in (INT, BOOL, PTR) or isinstance(lt, RefT)):
                hint = []
                if lt == STR and rt == STR:
                    hint = ["Texte vergleicht man mit str_eq(a, b) aus std.vl"]
                if lt == HANDLE and rt == HANDLE:
                    hint = ["Handles vergleicht man nicht — kind(h) und is_none(h) sagen, was es ist"]
                self.err(e.tok, "%s vergleicht nur gleiche Typen (int, bool, ptr, &Struktur), nicht %s und %s" % (
                    op, lt, rt), hint)
            self.emit("eq" if op == "==" else "ne")
            return BOOL
        if op in ("<", ">", "<=", ">="):
            if lt != rt or lt not in (INT, PTR):
                self.err(e.tok, "%s braucht zwei int (oder zwei ptr), nicht %s und %s" % (op, lt, rt))
            if lt == INT:
                self.emit({"<": "lt_s", ">": "gt_s", "<=": "le_s", ">=": "ge_s"}[op])
            else:   # Zeiger: vorzeichenlos; <= und >= gibt es im Bytecode nur als "nicht > / nicht <"
                self.emit(*{"<": ["lt_u"], ">": ["gt_u"], "<=": ["gt_u", "eqz"], ">=": ["lt_u", "eqz"]}[op])
            return BOOL
        if op == "+" and lt == PTR and rt == INT:
            self.emit("add")
            return PTR
        if op == "-" and lt == PTR and rt == PTR:
            self.emit("sub")
            return INT
        if op == "-" and lt == PTR and rt == INT:
            self.emit("sub")
            return PTR
        if lt != INT or rt != INT:
            self.err(e.tok, "%s braucht zwei int, nicht %s und %s" % (op, lt, rt))
        self.emit({"+": "add", "-": "sub", "*": "mul", "/": "div_s", "%": "rem_s", "&": "and", "|": "or",
                   "^": "xor", "<<": "shl", ">>": "shr_s"}[op])
        return INT

    def call(self, e):
        name = e.name
        if e.qual is not None:
            if self.lookup(e.qual) is not None or e.qual not in self.mod.aliases:
                self.err(e.tok, "nur Funktionen können aufgerufen werden — %s ist kein Modul" % e.qual)
            s = self.find_qual(self.mod, e.qual, name, e.tok)
            if s.kind != "fn":
                self.err(e.tok, "%s.%s ist keine Funktion" % (e.qual, name))
            return self.user_call(e, s)
        if name in BUILTINS:
            return self.builtin(e)
        v = self.lookup(name)
        if v is not None:
            self.err(e.tok, "%s ist eine Variable, keine Funktion" % name)
        s = self.find(self.mod, name, e.tok)
        if s is None or s.kind != "fn":
            if s is not None:
                self.err(e.tok, "%s ist keine Funktion" % name)
            self.err(e.tok, "unbekannte Funktion %s" % name,
                     suggest(name, list(BUILTINS) + [n for n, x in self.mod.syms.items() if x.kind == "fn"]
                             + [n for sub, _ in self.mod.imports for n, x in sub.syms.items() if x.pub and x.kind == "fn"])
                     + self.hidden_hint(self.mod, name))
        return self.user_call(e, s)

    def user_call(self, e, s):
        params, ret = self.sig_of(s)
        if len(e.args) != len(params):
            self.err(e.tok, "%s erwartet %d Argument(e), nicht %d" % (s.name, len(params), len(e.args)),
                     ["fn %s(%s)" % (s.name, ", ".join("%s: %s" % (n, t) for n, t, _ in params))])
        for a, (_, pt, _) in zip(e.args, params):
            self.want(a, self.rvalue(a), pt)
        self.emit("call " + s.mangled)
        self.cur_calls.add(s.mangled)
        if ret is not None and is_text(ret):
            self.uses_ret2 = True
            self.emit("push " + RET2, "load64")
        return ret

    def builtin(self, e):
        name = e.name
        ptys, ret = BUILTINS[name]
        if name == "spawn":
            if not 1 <= len(e.args) <= 9:
                self.err(e.tok, "spawn(programm, h1, ..., h8): ein Programm und höchstens 8 Handles")
            for a in e.args:
                self.want(a, self.rvalue(a), HANDLE)
            self.emit("task.spawn %d" % (len(e.args) - 1))
            return HANDLE
        if name == "spawn_in":
            if not 2 <= len(e.args) <= 10:
                self.err(e.tok, "spawn_in(bank, programm, h1, ..., h8): eine Bank, ein Programm und höchstens 8 Handles")
            for a in e.args:
                self.want(a, self.rvalue(a), HANDLE)
            self.emit("task.spawnb %d" % (len(e.args) - 2))
            return HANDLE
        if name in ("send", "try_send"):
            if not 2 <= len(e.args) <= 6:
                self.err(e.tok, "%s(sendeende, text, h1, ..., h4): höchstens 4 Handles" % name)
            self.want(e.args[0], self.rvalue(e.args[0]), HANDLE)
            self.want(e.args[1], self.rvalue(e.args[1]), STR)
            for a in e.args[2:]:
                self.want(a, self.rvalue(a), HANDLE)
            self.emit("%s %d" % ("chan.send" if name == "send" else "chan.trysend", len(e.args) - 2))
            return INT
        if name == "sender":
            # Etappe 18: sender(rx, marke) prägt ein Sendeende mit Marke (nur wer rx hat, kann das)
            if not 1 <= len(e.args) <= 2:
                self.err(e.tok, "sender(empfang) oder sender(empfang, marke)")
            self.want(e.args[0], self.rvalue(e.args[0]), HANDLE)
            if len(e.args) == 2:
                self.want(e.args[1], self.rvalue(e.args[1]), INT)
            self.emit("cap.callh 2 %d" % (len(e.args) - 1))
            return HANDLE
        if name in ("len", "addr", "size"):
            if len(e.args) != 1:
                self.err(e.tok, "%s erwartet 1 Argument, nicht %d" % (name, len(e.args)))
            a = e.args[0]
            if name == "size":
                bs = self.buf_sym(a)
                if bs is not None:
                    self.emit("push %d" % bs.node.size)
                    return INT
            v = self.local_text(a)
            if v is not None and name != "size":
                self.emit("local.get " + v.vm[1 if name == "len" else 0])
                return INT if name == "len" else PTR
            r = self.expr(a)
            if name == "len":
                if not r.place and is_text(r.ty):
                    self.emit("swap", "drop")
                    return INT
                if r.place and isinstance(r.ty, Arr):
                    self.emit("drop", "push %d" % r.ty.n)
                    return INT
                self.err(a.tok, "len(...) nimmt einen Text, Ausschnitt oder ein Feld, nicht %s" % (r.ty or "nichts"))
            if name == "addr":
                if not r.place and is_text(r.ty):
                    self.emit("drop")
                    return PTR
                if r.place:
                    e.place_size = size_of(r.ty)      # für die Prüfung bei recv, disk_read ...
                    return PTR
                self.err(a.tok, "addr(...) nimmt einen Text, Ausschnitt oder Speicherplatz, nicht %s" % (r.ty or "nichts"))
            if r.place:
                self.emit("drop", "push %d" % size_of(r.ty))
                return INT
            self.err(a.tok, "size(...) nimmt einen Puffer oder einen Speicherplatz (var, Feld, Element)")
        if name == "text":
            if len(e.args) == 1:
                t = self.rvalue(e.args[0])
                if t != Slice(BYTE) and t != STR:
                    self.err(e.args[0].tok, "text(b) nimmt einen []byte, nicht %s" % t)
                return STR
            if len(e.args) != 2:
                self.err(e.tok, "text(p, n) oder text(b: []byte)")
            self.want(e.args[0], self.rvalue(e.args[0]), PTR)
            self.want(e.args[1], self.rvalue(e.args[1]), INT)
            return STR
        if len(e.args) != len(ptys):
            self.err(e.tok, "%s erwartet %d Argument(e), nicht %d" % (name, len(ptys), len(e.args)),
                     ["%s(%s)" % (name, ", ".join(ptys))])
        if name == "cap":
            a = e.args[0]
            k = self.const_value_of(a)
            if k is None or not 0 <= k < 32:
                self.err(a.tok, "cap(n): n muss eine feste Zahl 0..31 sein", ["cap_at(i) nimmt auch Variablen"])
            self.emit("cap.get %d" % k)
            return HANDLE
        # Builtins, die der Kernel in einen Puffer schreiben lässt (Ziel, max = das Argument dahinter):
        # die VM prüft nur den ganzen Programmspeicher — ist das Ziel ein Puffername, prüft VL
        # gleich nach max, dass es hineinpasst (sonst schriebe der Kernel in den nächsten Puffer).
        # Seit Etappe 19 nicht immer das letzte Argument: recv_for(rx, puffer, max, ms).
        target = {"recv": 1, "program_name": 2, "last_error": 0, "task_list": 1,
                  "disk_read": 2, "disk_write": 2, "recv_for": 1, "nic_recv": 1, "nic_send": 1,
                  "mouse_recv": 1}.get(name)
        for k, (a, pt) in enumerate(zip(e.args, ptys)):
            self.want(a, self.rvalue(a), PRIMS[pt])
            if k == 0 and name in BUILTIN_KIND:
                # Dieselbe Operationsnummer bedeutet bei jedem Objekttyp etwas anderes (hlen auf einem
                # Widerrufer wäre revoke): VL prüft die Art. Leer oder widerrufen (0) lässt es durch —
                # dann bricht die Operation selbst ab, mit dem richtigen Grund
                # Art t ist in Ordnung, wenn t * (t - K) == 0
                th, tk = self.temp_h(), self.temp_k()
                self.emit("local.tee " + th, "cap.type", "local.tee " + tk, "local.get " + tk,
                          "push %d" % BUILTIN_KIND[name], "sub", "mul", "if", "trap %d" % TRAP_KIND, "end",
                          "local.get " + th)
            if target is not None and k == target + 1:
                bs = self.buf_sym(e.args[target])
                size = bs.node.size if bs is not None else getattr(e.args[target], "place_size", None)
                if size is not None:
                    # Platte: das Argument zählt Sektoren — so viele ganze passen in den Puffer
                    room = size // 512 if name in ("disk_read", "disk_write") else size
                    t = self.temp()
                    self.emit("local.tee " + t, "push %d" % room, "gt_u",
                              "if", "trap %d" % TRAP_BUF, "end", "local.get " + t)
        if name == "canvas_dirty":
            # schreibt immer 32 Bytes (x, y, b, h) — ist das Ziel ein Puffer, muss er so groß sein (Review-Fund)
            bs = self.buf_sym(e.args[1])
            size = bs.node.size if bs is not None else getattr(e.args[1], "place_size", None)
            if size is not None and size < 32:
                self.err(e.args[1].tok, "canvas_dirty schreibt 32 Bytes, der Puffer hat nur %d" % size)
        self.emit(*BUILTIN_CODE[name])
        return PRIMS[ret] if ret else None


def main():
    ap = argparse.ArgumentParser(description="VL-Compiler für void")
    ap.add_argument("source")
    ap.add_argument("-o", "--output")
    ap.add_argument("-S", action="store_true", help="Assembler-Text ausgeben statt Bytecode")
    args = ap.parse_args()
    try:
        asm = Compiler().compile(args.source)
        if args.S:
            sys.stdout.write(asm)
            return 0
        blob = vasm.assemble(asm)
    except VLErrors as es:
        for e in es.errors[:MAX_ERRORS]:
            sys.stderr.write(e.render() + "\n\n")
        more = " (die ersten %d gezeigt; danach hört der Compiler auf zu suchen)" % MAX_ERRORS \
            if len(es.errors) >= MAX_ERRORS else ""
        sys.stderr.write("%d Fehler%s\n" % (len(es.errors), more))
        return 1
    except VLError as e:
        sys.stderr.write(e.render() + "\n")
        return 1
    except vasm.AsmError as e:
        sys.stderr.write("Fehler im erzeugten Assembler (Fehler im Compiler?): %s\n" % e)
        return 1
    if not args.output:
        sys.stderr.write("-o DATEI oder -S angeben\n")
        return 1
    with open(args.output, "wb") as fh:
        fh.write(blob)
    return 0


if __name__ == "__main__":
    sys.exit(main())
