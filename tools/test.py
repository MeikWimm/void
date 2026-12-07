#!/usr/bin/env python3
"""Automatische Boot-Tests für void (make test).

Jeder Test startet void in QEMU ohne Fenster — mit einer eigenen Kernel-
Kommandozeile (z. B. test=uaf oder step=1) —, liest die serielle Konsole mit,
tippt bei Bedarf Befehle ein und prüft die Ausgabe. COM2 (der Trace-Export
aus explain.c) landet in einer Datei und wird mitgeprüft.

  python3 tools/test.py              alle Tests
  python3 tools/test.py shell nmi    nur diese (Namen oder Anfänge davon)
  python3 tools/test.py -l           Tests auflisten
  python3 tools/test.py -v shell     Konsole des Tests mit ausgeben
  python3 tools/test.py -j 1         nacheinander statt parallel

Ein Test besteht aus Schritten wie  vm.expect("void> ")  (warten, bis das
kommt) und  vm.send("ls\\r")  (tippen). Schlägt ein Schritt fehl, zeigt der
Bericht das Ende der Konsole.
"""
import argparse
import concurrent.futures
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
BUILD = os.path.join(ROOT, "build")
OVMF = "/usr/share/edk2/ovmf/OVMF_CODE.fd"
ANSI = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")
TRACE_END = "@@VOID-TRACE-END@@"


class Failed(Exception):
    pass


# ============================================================ ISO bauen

def build_iso(cmdline, path):
    """Wie build_iso im Makefile, aber mit timeout 0 und einer festen Kommandozeile."""
    root = path + ".root"
    shutil.rmtree(root, ignore_errors=True)
    os.makedirs(os.path.join(root, "boot", "limine"))
    os.makedirs(os.path.join(root, "EFI", "BOOT"))
    shutil.copy(os.path.join(BUILD, "void.elf"), os.path.join(root, "boot", "void.elf"))
    shutil.copy(os.path.join(BUILD, "programs.tar"), os.path.join(root, "boot", "programs.tar"))
    with open(os.path.join(root, "boot", "limine", "limine.conf"), "w") as f:
        f.write("timeout: 0\n\n/void\n    protocol: limine\n    path: boot():/boot/void.elf\n"
                "    module_path: boot():/boot/programs.tar\n    cmdline: %s\n" % cmdline)
    lim = os.path.join(ROOT, "limine")
    for name in ("limine-bios.sys", "limine-bios-cd.bin", "limine-uefi-cd.bin"):
        shutil.copy(os.path.join(lim, name), os.path.join(root, "boot", "limine"))
    shutil.copy(os.path.join(lim, "BOOTX64.EFI"), os.path.join(root, "EFI", "BOOT"))
    subprocess.run(["xorriso", "-as", "mkisofs", "-R", "-r", "-J", "-b", "boot/limine/limine-bios-cd.bin",
                    "-no-emul-boot", "-boot-load-size", "4", "-boot-info-table", "-hfsplus",
                    "-apm-block-size", "2048", "--efi-boot", "boot/limine/limine-uefi-cd.bin",
                    "-efi-boot-part", "--efi-boot-image", "--protective-msdos-label", root, "-o", path],
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    subprocess.run([os.path.join(lim, "limine"), "bios-install", path], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    shutil.rmtree(root)


# ============================================================ QEMU steuern

def free_udp_port():
    """Einen freien UDP-Port auf 127.0.0.1 finden (kurz belegen, dann freigeben)."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


class Vm:
    """Ein laufendes void in QEMU. COM1 = stdin/stdout, COM2 = Datei, Monitor = Unix-Socket."""

    def __init__(self, iso, uefi=False, mem="256M", disk="fresh", net=None):
        """disk: "fresh" = neue, leere 64-MiB-Platte (wie make run); "fresh8" = die alte 8-MiB-Platte (für Tests,
        die mit ihrer Aufteilung rechnen); None = keine; sonst Pfad eines Abbilds.
        net (Etappe 19): None = keine Netzkarte; "user" = QEMUs eingebautes Netz (Gateway 10.0.2.2),
        UDP-Port self.udp_port des Rechners -> Port 7 im Gast, self.liefer_port -> Port 21 (Etappe 21); ("dgram", peer) = die Rahmen gehen als
        UDP-Pakete an einen Partner im Test (peer: ein Peer-Objekt, siehe EthPeer)."""
        # Kurzer Pfad: Unix-Sockets dürfen höchstens 108 Zeichen lang sein
        self.tmp = tempfile.mkdtemp(prefix="vt-", dir="/tmp" if os.path.isdir("/tmp") else None)
        self.mon_path = os.path.join(self.tmp, "m")
        self.com2 = os.path.join(self.tmp, "com2")
        self.iso, self.uefi = iso, uefi
        cmd = ["qemu-system-x86_64", "-M", "q35", "-m", mem, "-cdrom", iso, "-boot", "d",
               "-display", "none", "-no-reboot", "-no-shutdown",
               "-serial", "stdio", "-serial", "file:" + self.com2,
               "-monitor", "unix:%s,server=on,wait=off" % self.mon_path]
        if uefi:
            cmd += ["-drive", "if=pflash,unit=0,format=raw,file=%s,readonly=on" % OVMF]
        # Etappe 14: Platte (virtio-blk, nur die moderne Schnittstelle)
        self.disk = None
        if disk in ("fresh", "fresh8"):
            self.disk = os.path.join(self.tmp, "disk.img")
            with open(self.disk, "wb") as f:
                f.truncate((8 if disk == "fresh8" else 64) << 20)
        elif disk is not None:
            self.disk = disk
        readonly = disk == "readonly"
        if readonly:
            self.disk = os.path.join(self.tmp, "disk.img")
            with open(self.disk, "wb") as f:
                f.truncate(64 << 20)
        if self.disk is not None:
            cmd += ["-drive", "file=%s,if=none,format=raw,id=platte%s" % (self.disk, ",readonly=on" if readonly else ""),
                    "-device", "virtio-blk-pci,drive=platte,disable-legacy=on"]
        # Etappe 19: Netzkarte
        self.net = net
        self.udp_port = None
        self.liefer_port = None
        if net == "user":
            self.udp_port = free_udp_port()
            self.liefer_port = free_udp_port()      # Etappe 21: -> Port 21 im Gast (annahme)
            cmd += ["-netdev", "user,id=netz,hostfwd=udp:127.0.0.1:%d-:7,hostfwd=udp:127.0.0.1:%d-:21"
                    % (self.udp_port, self.liefer_port),
                    "-device", "virtio-net-pci,netdev=netz,disable-legacy=on"]
        elif isinstance(net, tuple) and net[0] == "dgram":
            peer = net[1]
            cmd += ["-netdev", "dgram,id=netz,local.type=inet,local.host=127.0.0.1,local.port=%d,"
                    "remote.type=inet,remote.host=127.0.0.1,remote.port=%d" % (peer.qemu_port, peer.port),
                    "-device", "virtio-net-pci,netdev=netz,disable-legacy=on"]
        self.proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.PIPE)
        self.raw = bytearray()
        self.lock = threading.Lock()
        self.pos = 0            # bis hierher hat expect() schon gelesen
        self.started = time.time()
        threading.Thread(target=self._reader, daemon=True).start()

    def _reader(self):
        while True:
            b = self.proc.stdout.read1(4096)
            if not b:
                return
            with self.lock:
                self.raw += b

    def text(self):
        """Bisherige Konsolenausgabe, ohne Farben und CR."""
        with self.lock:
            s = self.raw.decode("utf-8", errors="replace")
        return ANSI.sub("", s).replace("\r", "")

    def expect(self, pattern, timeout=60):
        """Warten, bis pattern (regulärer Ausdruck) nach der letzten Stelle auftaucht."""
        rx = re.compile(pattern)
        deadline = time.time() + timeout
        while True:
            t = self.text()
            m = rx.search(t, self.pos)
            if m:
                self.pos = m.end()
                return m
            if self.proc.poll() is not None:
                raise Failed("QEMU hat sich beendet, bevor %r kam" % pattern)
            if time.time() > deadline:
                raise Failed("nach %d s nicht gesehen: %r" % (timeout, pattern))
            time.sleep(0.05)

    def expect_not(self, pattern, where=None):
        t = self.text() if where is None else where
        m = re.search(pattern, t)
        if m:
            raise Failed("unerwartet in der Ausgabe: %r" % m.group(0))

    def send(self, s, delay=0.0):
        """Tippen (über COM1). Enter im Terminal ist \\r."""
        for ch in (s if delay else [s]):
            self.proc.stdin.write(ch.encode("utf-8"))
            self.proc.stdin.flush()
            if delay:
                time.sleep(delay)

    def line(self, cmd, prompt="void> ", timeout=60):
        """Einen Shell-Befehl eintippen und warten, bis die Shell wieder bereit ist."""
        self.send(cmd + "\r")
        self.expect(r"(?:^|\n)" + re.escape(prompt), timeout)     # Prompt am Zeilenanfang
        return self.text()

    def monitor(self, cmd):
        """Befehl an den QEMU-Monitor (z. B. "nmi")."""
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        for _ in range(100):
            try:
                s.connect(self.mon_path)
                break
            except OSError:
                time.sleep(0.05)
        s.sendall((cmd + "\n").encode())
        time.sleep(0.3)
        s.close()

    def com2_text(self, wait_for=TRACE_END, timeout=30):
        deadline = time.time() + timeout
        while True:
            try:
                with open(self.com2, encoding="utf-8", errors="replace") as f:
                    t = f.read()
            except OSError:
                t = ""
            if wait_for is None or wait_for in t or time.time() > deadline:
                return t
            time.sleep(0.1)

    def stop(self):
        """QEMU beenden, aber die Dateien (Platte) behalten — für einen zweiten Start."""
        if self.proc.poll() is None:
            self.proc.kill()
        self.proc.wait()

    def close(self):
        self.stop()
        shutil.rmtree(self.tmp, ignore_errors=True)


# ============================================================ Bildschirm prüfen

_FONT = None


def font():
    """Die Schrift aus kernel/src/font.c: Liste von 16 Bytes je Zeichen ab U+0020."""
    global _FONT
    if _FONT is None:
        with open(os.path.join(ROOT, "kernel", "src", "font.c")) as f:
            _FONT = [[int(b, 16) for b in m.group(1).split(",")]
                     for m in re.finditer(r"\{((?:\s*0x[0-9a-f]{2},?){16})\s*\}", f.read())]
    return _FONT


def screendump(vm):
    """Bildschirm über den QEMU-Monitor holen: (Breite, Höhe, Pixel als bytes RGB)."""
    path = os.path.join(vm.tmp, "screen.ppm")
    if os.path.exists(path):
        os.remove(path)             # sonst läse ein zweiter Aufruf das alte Bild
    vm.monitor("screendump " + path)
    last = -1
    for _ in range(100):            # fertig, wenn die Datei da ist und nicht mehr wächst
        size = os.path.getsize(path) if os.path.exists(path) else -1
        if size > 15 and size == last:
            break
        last = size
        time.sleep(0.1)
    try:
        with open(path, "rb") as f:
            data = f.read()
    except OSError:
        raise Failed("screendump: kein Bild bekommen")
    m = re.match(rb"P6\s+(\d+)\s+(\d+)\s+(\d+)\s", data)
    if not m:
        raise Failed("screendump lieferte kein PPM-Bild")
    w, h = int(m.group(1)), int(m.group(2))
    return w, h, data[m.end():m.end() + w * h * 3]


def check_screen(vm, nlines=4, lines=None):
    """Die letzten Zeilen der seriellen Ausgabe müssen auf dem Bildschirm stehen — Pixel für Pixel,
    untereinander, und darunter nur noch leere Zeilen (nach "Bildschirm löschen" steht der Text oben)."""
    time.sleep(0.3)
    w, h, px = screendump(vm)
    rows, cols = h // 16, w // 8
    bg = px[(h - 1) * w * 3 + (w - 1) * 3:(h - 1) * w * 3 + (w - 1) * 3 + 3]   # Ecke unten rechts: Rand
    expected = lines if lines is not None else vm.text().split("\n")[-nlines:]
    nlines = len(expected)
    glyphs = font()

    def row_matches(row, text):
        for col in range(cols):
            ch = text[col] if col < len(text) else " "
            cp = ord(ch)
            if not 0x20 <= cp <= 0xFF:
                continue
            g = glyphs[cp - 0x20]
            for y in range(16):
                o = ((row * 16 + y) * w + col * 8) * 3
                bits = 0
                for x in range(8):
                    if px[o + 3 * x:o + 3 * x + 3] != bg:
                        bits |= 0x80 >> x
                if bits != g[y]:
                    return False
        return True

    # von unten: leere Zeilen überspringen, dann müssen die erwarteten Zeilen kommen
    last = rows - 1
    while last >= nlines - 1 and row_matches(last, "") and expected[-1].strip():
        last -= 1
    for k, text in enumerate(reversed(expected)):
        if not row_matches(last - k, text):
            raise Failed("Bildschirm Zeile %d: erwartet %r — steht dort nicht" % (last - k, text))


# ============================================================ Die Tests

TESTS = []      # (name, kommandozeile, funktion, optionen)


def test(name, cmdline="", uefi=False, needs=None, disk="fresh", net=None):
    def deco(fn):
        TESTS.append((name, cmdline, fn, {"uefi": uefi, "needs": needs, "disk": disk, "net": net,
                                          "doc": (fn.__doc__ or "").strip()}))
        return fn
    return deco


NO_CRASH = r"KERNEL PANIC|CPU-EXCEPTION|unbehandelter Interrupt"


def boot_to_shell(vm, timeout=120):
    vm.expect(r"Etappe 9 ok", timeout)
    m = vm.expect(r"void> |Welt aus Sicherung Nr\. \d+ wiederhergestellt", 30)
    if m.group(0) != "void> ":
        # Etappe 15: eine geladene Shell wartet oft schon auf eine Eingabe — Enter zeigt den Prompt
        try:
            vm.expect(r"void> ", 2)
        except Failed:
            vm.send("\r")
            vm.expect(r"void> ", 30)


def warte_im_text(vm, pattern, seit=0, timeout=30):
    """Warten, bis pattern irgendwo ab Stelle seit der Konsole steht — für Ausgaben von Hintergrund-Jobs,
    die vor oder nach dem Prompt kommen können (expect sucht nur hinter der letzten gefundenen Stelle)."""
    deadline = time.time() + timeout
    while not re.search(pattern, vm.text()[seit:]):
        if time.time() > deadline:
            raise Failed("nach %d s nicht gesehen: %r" % (timeout, pattern))
        time.sleep(0.05)


def reboot(vm, iso=None):
    """QEMU beenden und mit derselben Platte neu starten (der Aufrufer schließt die neue VM)."""
    vm.stop()
    nvm = Vm(iso or vm.iso, disk=vm.disk, net=vm.net)
    nvm.peer = getattr(vm, "peer", None)
    return nvm


# Testprogramme in programs/tests/ und was mit ihnen beim Start passieren muss
BOOT_PROGRAMS = [
    ("badjump", r"abgelehnt .*Sprungtiefe"),
    ("forge", r"abgelehnt .*erwartet Handle, liegt Zahl"),
    ("underflow", r"abgelehnt .*Stapel leer"),
    ("deep", r"abgebrochen Aufrufe zu tief"),
    ("div0", r"abgebrochen Division durch 0"),
    ("escalate", r"abgebrochen Handle hat kein Leserecht"),
    ("forever", r"abgebrochen Zeitbudget aufgebraucht"),
    ("inject", r"abgebrochen Handle hat kein Leserecht"),
    ("kanalkreis", r"beendet +Exit-Code 0"),
    ("oob", r"abgebrochen Speicherzugriff außerhalb"),
    ("usedropped", r"abgebrochen Handle ist geschlossen"),
    ("vl_grenze", r"abgebrochen Index außerhalb des Puffers"),
    ("leer", r"abgebrochen Handle ist leer"),
    ("ausgabe", r"beendet +Exit-Code 0"),
    ("widerruf", r"abgebrochen Handle wurde widerrufen"),
    ("widerruf_um", r"abgebrochen cap\.wrap: dieser Widerrufer ist schon umgelegt"),
    ("widerruf_recht", r"abgebrochen Handle hat kein Schreibrecht"),
    ("widerruf_post", r"beendet +Exit-Code 0"),
    # Etappe 16: Handle-Listen und Felder
    ("hlist_ok", r"beendet +Exit-Code 0"),
    ("hlist_recht", r"abgebrochen Handle hat kein Schreibrecht"),
    ("hlist_weitergabe", r"abgebrochen list\.put: das Handle darf nicht weitergegeben werden"),
    ("hlist_kreis", r"abgebrochen list\.put: Listen dürfen keine Listen enthalten"),
    ("hlist_empfang", r"abgebrochen list\.put: Empfangsenden dürfen nicht in Listen"),
    ("hlist_platz", r"abgebrochen list\.get: diesen Platz gibt es in der Liste nicht"),
    ("hlist_gross", r"abgebrochen list\.new: eine Liste hat 1 bis 256 Plätze"),
    ("hlist_art", r"abgebrochen Handle ist von der falschen Art"),
    ("vl_feld", r"abgebrochen Index außerhalb des Feldes"),
    ("vl_bereich", r"abgebrochen Bereich ungültig"),
    # Kern: Kontingent pro Marke (Fund aus dem Test zu Etappe 20)
    ("marke_kontingent", r"beendet +Exit-Code 0"),
    # Etappe 19: recv mit Frist, Art der Netzkarte
    ("frist", r"beendet +Exit-Code 0"),
    ("frist_negativ", r"abgebrochen recv_for: höchstens einen Tag, und nicht negativ"),
    ("nic_art", r"abgebrochen Handle ist von der falschen Art"),
    # Etappe 18: Marken
    ("marke_ok", r"beendet +Exit-Code 0"),
    ("marke_fremd", r"abgebrochen Handle hat kein Leserecht"),
    ("marke_senden", r"abgebrochen Handle wurde widerrufen"),
    # Etappe 21: Programme aus Bytes
    ("bau_ok", r"beendet +Exit-Code 0"),
    ("bau_bereich", r"abgebrochen Katalog\.build: Bytes liegen außerhalb des Programmspeichers"),
    ("bau_recht", r"abgebrochen Handle hat kein Leserecht"),
]


@test("boot", "")
def t_boot(vm):
    """Normaler Start bis zur Shell, alle Programme geprüft, Trace auf COM2."""
    boot_to_shell(vm)
    t = vm.text()
    vm.expect_not(NO_CRASH)
    # Jedes Testprogramm: abgelehnt vom Verifier oder zur Laufzeit abgebrochen — der Kernel läuft weiter
    for name, want in BOOT_PROGRAMS:
        # bis zur nächsten Zeile, die wieder links mit "  name" beginnt (dazwischen: Ausgaben des Programms)
        m = re.search(r"tests/%s\.vbc +([\s\S]*?)(?=\n  \S|\n\n)" % name, t)
        if not m or not re.search(want, m.group(1)):
            raise Failed("tests/%s.vbc: erwartet %r, war %r" % (name, want, m.group(0) if m else None))
    # Programmtext wird gefiltert: überlang/C1/Surrogat -> '?', gültige Zeichen bleiben
    if ("utf8: A???B C??D E???F gut: ä€\n" not in t or "geteilt: ä|€|\n" not in t
            or "abgebrochen: ??X\n" not in t):
        raise Failed("tests/ausgabe.vbc: Filter für Programmtext stimmt nicht")
    check_schubladen(t[t.index("Ablage (Schubladen statt Dateien"):])
    # Etappe 21: baukasten baut ein Programm aus Bytes und lässt drei Fälschungen abweisen
    for want in ("bau: Hallo! Ich war eben noch Bytes", "bau endete mit Exit-Code 42",
                 "letztes Byte kaputt -> leeres Handle: bau: f0: Funktion endet nicht mit end",
                 "Zahl statt Handle -> leeres Handle: bau: f0, Byte 27 (cap.call): erwartet Handle, liegt Zahl",
                 'Name "mit leerzeichen" -> leeres Handle: Programmname'):
        if want not in t:
            raise Failed("baukasten: %r fehlt" % want)
    if "keine Netzkarte — Vorführung übersprungen" not in t:
        raise Failed("ohne Netzkarte: die Vorführung netzkarte wurde nicht übersprungen")
    for name in ("hello", "fib", "caps", "primzahlen", "sprache"):
        if not re.search(r"%s\.vbc\s+geprüft.*läuft:" % name, t):
            raise Failed("%s.vbc lief beim Start nicht" % name)
    if "beendet    Exit-Code" not in t:
        raise Failed("kein Programm ist beim Start normal beendet")
    c2 = vm.com2_text()
    if TRACE_END not in c2 or '"crashed": false' not in c2.replace('"crashed":false', '"crashed": false'):
        raise Failed("Trace-Export auf COM2 fehlt oder meldet einen Absturz")
    # Etappe 10: Schattenbild und Ring sind wirklich in Benutzung, nichts verworfen
    m1, m2 = re.search(r'"shadow_bytes":\s*(\d+)', c2), re.search(r'"out_dropped":\s*(\d+)', c2)
    if not m1 or int(m1.group(1)) == 0:
        raise Failed("kein Schattenbild in Benutzung")
    if not m2 or int(m2.group(1)) != 0:
        raise Failed("Ausgabe-Ring hat Bytes verworfen")


def check_schubladen(t):
    """Etappe 18: was die Vorführung schubladen (beim Start und in der Shell) zeigen muss."""
    for want in ['drei Sendeenden, ein Kanal: "von b" (Marke 2) "von c" (Marke 3) "von a" (Marke 1)',
                 'schubladen_kind: in meiner Schublade liegt: plan uhr\n',
                 'schubladen_kind: plan = erst Etappe 18, dann 19\n',
                 'schubladen_kind: legen("plan", ...) -> diese Schublade ist nur zum Lesen\n',
                 'schubladen_kind: schublade("neu") -> leer',
                 'schubladen: schubladen_kind endete mit Exit-Code 0\n',
                 'lesen(wurzel, "lang") -> 600 Bytes, alle gleich\n',
                 'legen(alt, "x", "y") mit dem alten Handle -> die Schublade gibt es nicht mehr\n',
                 'weg(wurzel, "geheim") mit Inhalt -> die Schublade ist nicht leer\n',
                 'geheim/pin = 4711',
                 'kaputte Anfrage -> recv = -1 (verworfen',
                 'die Ablage endet von selbst, Exit-Code 0\n']:
        if want not in t:
            raise Failed("schubladen: %r fehlt" % want)
    if not re.search(r'schubladen_kind: holen\("uhr"\) -> \d+ ms seit dem Start', t):
        raise Failed("schubladen_kind: holen(uhr) ging nicht")


@test("shell", "")
def t_shell(vm):
    """Shell-Befehle: hilfe, ls, rechte, zeit, echo, run (mit und ohne Rechte), ende."""
    boot_to_shell(vm)
    vm.pos = len(vm.text())
    t = vm.line("hilfe")
    if "run NAME" not in t[-2000:]:
        raise Failed("hilfe zeigt run nicht")
    before = len(vm.text())
    vm.line("ls")
    for prog in ("hello", "shell", "echo", "rechner"):
        if not re.search(r"\n  %s\n" % prog, vm.text()[before:]):
            raise Failed("ls zeigt %s nicht" % prog)
    vm.line("rechte")
    if not re.search(r"Konsole: lesen schreiben weitergeben", vm.text()):
        raise Failed("rechte: Konsole hat nicht alle Rechte")
    vm.line("zeit")
    if not re.search(r"\d+,\d{3} s seit dem Start", vm.text()):
        raise Failed("zeit zeigt keine Zeit")
    vm.line("echo Grüße aus void")
    if "\nGrüße aus void\n" not in vm.text():
        raise Failed("echo gibt den Text nicht (oder ohne Umlaute) aus")
    vm.line("run hello")
    if not re.search(r"\[hello beendet, Exit-Code 0, \d+ ms\]", vm.text()):
        raise Failed("run hello endet nicht mit Exit-Code 0")
    # echo ohne +lesen: kein Leserecht -> echo bricht ab, die Shell bleibt
    vm.line("run echo")
    if not re.search(r"\[echo abgebrochen", vm.text()):
        raise Failed("run echo ohne +lesen bricht nicht ab")
    # echo mit +lesen: fragt nach dem Namen
    vm.send("run echo +lesen\r")
    vm.expect(r"Wie heißt du\?", 30)
    vm.send("Ada\r")
    vm.expect(r"Hallo, Ada! Schön, dass du da bist", 30)
    vm.expect(r"\[echo beendet", 30)
    vm.expect(r"void> ", 30)
    # Ein Programm, das selbst Programme startet, braucht den Katalog
    vm.line("run tasks +katalog", timeout=120)
    if not re.search(r"\[tasks beendet, Exit-Code", vm.text()):
        raise Failed("run tasks +katalog endet nicht normal")
    # Etappe 11: was es nicht gibt, meldet die Shell selbst (leeres Handle + last_error)
    vm.line("run gibtsnicht")
    if "open: Programm gibtsnicht gibt es nicht" not in vm.text():
        raise Failed("run gibtsnicht: kein Grund aus last_error")
    vm.line("run " + "x" * 60)
    if "open: Programmname leer oder länger als 40 Bytes" not in vm.text():
        raise Failed("run mit sehr langem Namen: kein Grund aus last_error")
    # Etappe 19: ohne Netzkarte kein Netz-Dienst — die Befehle sagen es, statt abzubrechen
    if "diese Shell hat kein Netz" not in out(vm, "ping 10.0.2.2"):
        raise Failed("ping ohne Netzkarte")
    if "+netz: diese Shell hat kein Netz" not in out(vm, "run widerhall +netz=7"):
        raise Failed("run +netz ohne Netzkarte")
    if "widerhall: kein Netz" not in out(vm, "run widerhall", timeout=30):
        raise Failed("widerhall ohne Zugang")
    # Etappe 22 (Fund aus dem Review: das brach die Shell ab)
    if "+namen: diese Shell hat keinen DNS-Dienst" not in out(vm, "run hello +namen"):
        raise Failed("run +namen ohne DNS-Dienst")
    if "diese Shell hat kein Netz" not in out(vm, "dns example.org"):
        raise Failed("dns ohne Netzkarte")
    vm.line("bla")
    if "unbekannter Befehl: bla" not in vm.text():
        raise Failed("unbekannter Befehl wird nicht gemeldet")
    vm.send("ende\r")
    vm.expect(r"Shell beendet", 30)
    vm.expect(r"zurück zur einfachen Eingabe", 30)
    vm.expect_not(NO_CRASH)


@test("step", "step=1")
def t_step(vm):
    """Schritt-für-Schritt-Modus: jede Seite erscheint, Enter blättert weiter."""
    m = vm.expect(r"Schritt 1/(\d+)", 60)
    total = int(m.group(1))
    for _ in range(3 * total):
        # Seitenende, die Tastatur-Probe ("Enter = weiter") — oder schon die Shell
        m = vm.expect(r"\[Enter/Leertaste\] weiter|\(Enter = weiter\)|void> ", 60)
        if m.group(0) == "void> ":
            break
        vm.send("\r")
    else:
        raise Failed("Schritt-Modus endet nicht")
    check_screen(vm, 2)
    pages = {int(k) for k in re.findall(r"Schritt (\d+)/%d" % total, vm.text())}
    if pages != set(range(1, total + 1)):
        raise Failed("Seiten fehlen: %s" % sorted(set(range(1, total + 1)) - pages))
    vm.expect_not(NO_CRASH)


@test("screen", "")
def t_screen(vm):
    """Der Bildschirm (Schattenbild -> Framebuffer) zeigt dasselbe wie die serielle Konsole."""
    boot_to_shell(vm)
    check_screen(vm, 3)
    vm.line("echo Bildschirm-Test äöü ß ÄÖÜ ¿¡")
    vm.line("zeit")
    check_screen(vm, 5)
    # Rücktaste: "abc" tippen, zwei Zeichen löschen, "x" dazu -> "ax"
    vm.send("echo abc\b\bx\r")
    vm.expect(r"void> ", 30)
    if "\nax\n" not in vm.text():
        raise Failed("Rücktaste: Shell gab nicht 'ax' aus")
    check_screen(vm, lines=["void> echo ax", "ax", "void> "])


@test("grenzen", "")
def t_grenzen(vm):
    """Etappe 11: open/spawn liefern leere Handles statt abzubrechen (programs/grenzen.vl)."""
    boot_to_shell(vm)
    vm.pos = len(vm.text())
    vm.line("run grenzen +katalog", timeout=60)
    t = vm.text()[vm.pos - 2000:]
    for want in (r"-> leeres Handle: Programm gibt_es_nicht gibt es nicht",
                 r"-> leeres Handle: Handle-Tabelle ist voll",
                 r"(\d+) Programme waren gleichzeitig offen",
                 r"-> leeres Handle: alle Task-Plätze belegt \(höchstens 16 Tasks\)",
                 r"13 Tasks laufen gleichzeitig",       # 16 Plätze: Shell, Ablage (Etappe 18), grenzen
                 r"wieder Platz: ein neuer Task lief",
                 r"\[grenzen beendet, Exit-Code 0"):
        if not re.search(want, t):
            raise Failed("grenzen: %r fehlt" % want)
    if "Shell abgebrochen" in vm.text():
        raise Failed("die Shell wurde neu gestartet")
    # ohne +katalog fehlt Handle 2: das ist ein Programmierfehler -> Abbruch, die Shell bleibt
    vm.line("run grenzen")
    if not re.search(r"\[grenzen abgebrochen", vm.text()):
        raise Failed("grenzen ohne Katalog bricht nicht ab")
    vm.line("zeit")
    vm.expect_not(NO_CRASH)


@test("kreis", "")
def t_kreis(vm):
    """Verklemmung: nur die Tasks im Wartekreis werden abgebrochen, nicht wer auf sie wartet."""
    boot_to_shell(vm)
    before = len(vm.text())
    vm.line("run kreis +katalog", timeout=60)
    t = vm.text()[before:]
    if len(re.findall(r"kreis_kind\.vbc abgebrochen: Verklemmung", t)) != 2:
        raise Failed("nicht genau die zwei Tasks im Kreis abgebrochen: %r" % t[-600:])
    if "kreis: beide abgebrochen, kreis läuft weiter" not in t or "[kreis beendet, Exit-Code 0" not in t:
        raise Failed("kreis lief nach der Verklemmung nicht weiter")
    if "shell.vbc abgebrochen" in t or "Shell abgebrochen" in t:
        raise Failed("die Shell wurde mit abgebrochen")


WIDERRUF_LINES = [
    r"widerruf: verleihe die Konsole an leiher",
    r"leiher: ich darf schreiben\n",
    r"enkel:  ich auch",
    r"widerruf: Widerrufer 1 umgelegt",
    r"\[Task \d+ enkel\.vbc abgebrochen: Handle wurde widerrufen\]",
    r"widerruf: leiher endete mit Exit-Code 7, unsere Konsole geht noch",
    r"widerruf: <- melder: eins",
    r"widerruf: <- melder: zwei",
    r"widerruf: Widerrufer 2 umgelegt",
    r"widerruf: recv liefert -1 — kein Sender mehr",
]


def check_widerruf(t):
    pos = 0
    for want in WIDERRUF_LINES:
        m = re.compile(want).search(t, pos)
        if not m:
            raise Failed("widerruf: %r fehlt (oder falsche Reihenfolge): %r" % (want, t[pos:pos + 1500]))
        pos = m.end()
    after = t[t.index("Widerrufer 1 umgelegt"):]
    if re.search(r"leiher: ich darf schreiben|enkel:  ich auch", after):
        raise Failed("nach dem Widerruf hat noch jemand mit der geliehenen Konsole geschrieben")
    if "leiher.vbc abgebrochen" in t:
        raise Failed("leiher hätte den Widerruf mit is_none bemerken sollen")
    if "melder.vbc abgebrochen" in t:
        raise Failed("melder hätte den Widerruf mit is_none bemerken sollen")


@test("widerruf", "")
def t_widerruf(vm):
    """Etappe 13: Widerruf beim Start und aus der Shell — auch der Enkel verliert die Konsole."""
    boot_to_shell(vm)
    t = vm.text()
    check_widerruf(t[t.index("Widerruf"):])
    before = len(vm.text())
    vm.line("run widerruf")
    if "widerruf braucht den Katalog" not in vm.text()[before:]:
        raise Failed("widerruf ohne Katalog: keine verständliche Meldung")
    before = len(vm.text())
    vm.line("run widerruf +katalog", timeout=60)
    t = vm.text()[before:]
    check_widerruf(t)
    if "[widerruf beendet, Exit-Code 0" not in t:
        raise Failed("widerruf endete in der Shell nicht normal: %r" % t[-600:])
    # ein später Widerruf weckt einen Wartenden — die Verklemmungs-Suche darf ihn nicht vorher abbrechen
    b2 = len(vm.text())
    vm.line("run spaet +katalog", timeout=30)
    t2 = vm.text()[b2:]
    if "spaet: recv liefert -1" not in t2 or "Verklemmung" in t2:
        raise Failed("spaet: %r" % t2[-600:])
    # nichts ist übrig: keine Tasks außer der Shell
    vm.line("ps")
    t = vm.text()[before:]
    if re.search(r"enkel|leiher|melder", t[t.rindex("ps"):]):
        raise Failed("nach widerruf laufen noch Tasks: %r" % t[-800:])


def check_bund(t):
    for want in (r"bund: 40 Sendeenden in einer Liste, in der eigenen Tabelle nur \d+ Handles",
                 r"bund_kind: Liste mit 40 Plätzen, nur zum Lesen",
                 r"bund: <- Bote 0 meldet sich\n[\s\S]*bund: <- Bote 17 meldet sich\n[\s\S]*bund: <- Bote 39 meldet sich",
                 r"bund_kind endete mit Exit-Code 3",
                 r"hget liefert einen Grabstein",
                 r"mit ihr alle 40 Sendeenden: recv liefert -1"):
        if not re.search(want, t):
            raise Failed("bund: %r fehlt in %r" % (want, t[-900:]))


@test("vl2", "")
def t_vl2(vm):
    """Etappe 16: VL 2.0 (Strukturen, Felder, Module) und Handle-Listen — beim Start und aus der Shell."""
    boot_to_shell(vm)
    t = vm.text()
    check_bund(t[t.index("Handle-Listen"):])
    b = len(vm.text())
    vm.line("run strukturen", timeout=30)
    t = vm.text()[b:]
    for want in (r"Erde +150 Mio km +1  <- hier sind wir", r"Jupiter +778 Mio km +95",
                 r"Summe der Abstände \(ein Ausschnitt abstaende\[0\.\.5\]\): 1322 Mio km, Größe einer Planet-Struktur: 48 Bytes",
                 r'erstes Wort: "void", das dritte ist eine Zahl: 43 - 1, ohne Ränder: "void zählt 42 Planeten", hex: 0xbeef',
                 r"\[strukturen beendet, Exit-Code 0"):
        if not re.search(want, t):
            raise Failed("strukturen: %r fehlt in %r" % (want, t[-900:]))
    b = len(vm.text())
    vm.line("run bund +katalog", timeout=30)
    t = vm.text()[b:]
    check_bund(t)
    if "[bund beendet, Exit-Code 0" not in t:
        raise Failed("bund endete in der Shell nicht normal: %r" % t[-600:])
    # Das einzige Sendeende liegt in einer Liste eines schlafenden Tasks: keine Verklemmung
    b = len(vm.text())
    vm.line("run listenpost +katalog", timeout=30)
    t = vm.text()[b:]
    if "listenpost: <- Post aus der Liste, nach 400 ms" not in t or "Verklemmung" in t:
        raise Failed("listenpost: %r" % t[-600:])
    # Nur noch ein Briefkasten (Schreibrecht) auf die Liste mit dem letzten Sendeende: hput(l, 0, none())
    # weckt den Wartenden später noch — die Verklemmungs-Suche darf ihn vorher nicht abbrechen
    b = len(vm.text())
    vm.line("run briefkasten +katalog", timeout=30)
    t = vm.text()[b:]
    if "briefkasten: Platz geleert, das Kind endete mit Exit-Code 5" not in t or "Verklemmung" in t:
        raise Failed("briefkasten: %r" % t[-600:])
    # Jobs in der Liste der Shell: acht Hintergrund-Jobs, keiner belegt einen Platz ihrer Tabelle
    for _ in range(8):
        vm.line("run uhrwerk &")
    if "schon 8 Jobs" not in out(vm, "run uhrwerk &"):
        raise Failed("der neunte Job wurde angenommen")
    if "Sicherung" not in out(vm, "rechte"):
        raise Failed("rechte nach 8 Jobs kaputt")
    for k in range(1, 9):
        vm.line("kill %d" % k)
    time.sleep(0.5)
    t = out(vm, "jobs")
    if "keine Jobs" not in t:
        raise Failed("nach kill 1..8 laufen noch Jobs: %r" % t)
    t = out(vm, "ps")
    if re.search(r"uhrwerk|bund|listenpost|strukturen", t):
        raise Failed("es laufen noch Tasks: %r" % t)
    vm.expect_not(NO_CRASH)


def check_speicher(t):
    for want in (r"speicher: Unter-Bank mit 256 KiB aus unserer Bank — eine Obergrenze",
                 r"speicher: die Bank des Jobs ist voll: 2\d\d KiB von 256 KiB — in unserer zählt das mit: 2\d\d KiB mehr belegt",
                 r"speicher: <- fresser: \d+ Felder zu 32 KiB, dann war die Bank voll",
                 r"speicher: Bank zerstört — 1 Task beendet \(fresser: Zustand 3\), sein Kanal ist weg: is_none = wahr",
                 r"speicher: in unserer Bank wieder 0 KiB mehr als vorher belegt — nichts ist übrig"):
        if not re.search(want, t):
            raise Failed("speicher: %r fehlt in %r" % (want, t[-900:]))


def root_used(vm):
    m = re.search(r"Wurzel-Bank: (\d+) von (\d+) KiB", out(vm, "speicher"))
    if not m:
        raise Failed("der Befehl speicher zeigt die Wurzel-Bank nicht")
    return int(m.group(1))


@test("speicher", "")
def t_speicher(vm):
    """Etappe 17: Speicherbänke — beim Start, Bank pro Job, wachsen bis zur Grenze, nichts bleibt übrig."""
    boot_to_shell(vm)
    t = vm.text()
    check_speicher(t[t.index("Speicherbänke"):])
    if "Speicherbank (Wurzel): lesen schreiben" not in out(vm, "rechte"):
        raise Failed("die Shell hat keine Wurzel-Bank")
    r0 = root_used(vm)
    t = out(vm, "run speicher +katalog +bank", timeout=30)
    check_speicher(t)
    if "[speicher beendet, Exit-Code 0" not in t:
        raise Failed("speicher endete nicht normal: %r" % t[-600:])
    t = out(vm, "run wachsen +bank +speicher=512", timeout=30)
    if "wachsen: bank_destroy(eigene Bank) = -1" not in t:
        raise Failed("die eigene Bank ließ sich zerstören?! %r" % t[-600:])
    m = re.search(r"wachsen: (\d+) KiB am Anfang, (\d+) KiB dazu, dann: mem\.grow: Speicherbank voll", t)
    if not m or not 256 <= int(m.group(2)) < 512:
        raise Failed("wachsen: %r" % t[-600:])
    m = re.search(r"wachsen: Bank (\d+) von 512 KiB", t)
    if not m or int(m.group(1)) < 400:
        raise Failed("wachsen: Bank fast voll erwartet: %r" % t[-600:])
    t = out(vm, "run wachsen +speicher=1", timeout=30)
    if "+speicher=KiB: zwischen 64 und 1048576" not in t:
        raise Failed("+speicher=1 wurde angenommen")
    # Hintergrund-Jobs zählen in ihren Bänken; nach ihrem Ende ist die Wurzel wieder wie vorher
    vm.line("run uhrwerk &")
    vm.line("run anbau &")
    time.sleep(1.5)
    t = out(vm, "speicher")
    if not re.search(r"\[1\] uhrwerk: \d+ von \d+ KiB", t) or not re.search(r"\[2\] anbau: (\d+) von \d+ KiB", t):
        raise Failed("speicher zeigt die Bänke der Jobs nicht: %r" % t)
    if int(re.search(r"\[2\] anbau: (\d+) von", t).group(1)) < 160:
        raise Failed("anbau: der gewachsene Speicher zählt nicht in seiner Bank: %r" % t)
    if not re.search(r"\[1\] uhrwerk  läuft seit \d+ ms, Speicher \d+ von \d+ KiB", out(vm, "jobs")):
        raise Failed("jobs zeigt den Speicher nicht")
    vm.line("kill 1")
    vm.line("kill 2")
    time.sleep(0.5)
    vm.line("jobs")
    r1 = root_used(vm)
    if r1 != r0:
        raise Failed("nach allen Jobs ist in der Wurzel-Bank %d statt %d KiB belegt" % (r1, r0))
    vm.expect_not(NO_CRASH)


@test("ablage", "")
def t_ablage(vm):
    """Etappe 18: die Ablage der Shell — leg/lies/weg, +schublade, Notizbuch, Handles unter Namen."""
    boot_to_shell(vm)
    if "Ablage (Wurzel-Schublade): schreiben weitergeben" not in out(vm, "rechte"):
        raise Failed("die Shell hat keine Ablage")
    if "(leer)" not in out(vm, "ablage"):
        raise Failed("die Ablage ist nach dem Start nicht leer")
    vm.line("leg briefe/gruss Hallo Welt, wie geht's?")
    t = out(vm, "ablage")
    if not re.search(r"briefe/ +Schublade", t):
        raise Failed("ablage zeigt die Schublade briefe nicht: %r" % t)
    t = out(vm, "ablage briefe")
    if not re.search(r"gruss +Text, 23 Bytes", t):
        raise Failed("ablage briefe: %r" % t)
    if "  Hallo Welt, wie geht's?\n" not in out(vm, "lies briefe/gruss"):
        raise Failed("lies briefe/gruss liefert nicht den Text")
    if "lies: gibt es nicht" not in out(vm, "lies briefe/nichts"):
        raise Failed("lies auf einen fehlenden Namen")
    if "keine Schublade nirgends/" not in out(vm, "lies nirgends/x"):
        raise Failed("lies legt Schubladen an?")
    if "weg: die Schublade ist nicht leer" not in out(vm, "weg briefe"):
        raise Failed("weg auf eine volle Schublade ging durch")
    if "keine Schublade gibts/" not in out(vm, "weg gibts/nicht"):
        raise Failed("weg legt Schubladen an?")
    if "leg: ist etwas anderes" not in out(vm, "leg briefe x"):
        raise Failed("leg über eine Schublade ging durch")
    # Notizbuch: die Notizen liegen in der Ablage, das Programm endet jedes Mal
    t = out(vm, "run notizbuch +schublade", timeout=30)
    if "notizbuch: 1. Notiz geschrieben" not in t:
        raise Failed("notizbuch: %r" % t[-600:])
    t = out(vm, "run notizbuch +schublade", timeout=30)
    if "notizbuch: 2. Notiz geschrieben" not in t or "notiz-1: geschrieben" not in t:
        raise Failed("notizbuch erinnert sich nicht: %r" % t[-600:])
    t = out(vm, "run notizbuch +schublade=privat/heft", timeout=30)
    if "notizbuch: 1. Notiz geschrieben" not in t:
        raise Failed("eine andere Schublade ist ein anderes Notizbuch: %r" % t[-600:])
    t = out(vm, "ablage notizbuch")
    if not re.search(r"anzahl +Text, 1 Bytes", t) or "notiz-2" not in t:
        raise Failed("ablage notizbuch: %r" % t)
    # Handles unter Namen: klingel legt ein Sendeende ab, rufer findet es
    vm.line("run klingel +schublade=treff &")
    vm.expect(r"klingel: liegt in der Schublade", 30)
    if not re.search(r"klingel +Handle \(Kanal\)", out(vm, "ablage treff")):
        raise Failed("ablage treff zeigt die Klingel nicht")
    if "rufer: keine Klingel" not in out(vm, "run rufer +schublade=woanders", timeout=30):
        raise Failed("rufer fand die Klingel in einer anderen Schublade")
    for _ in range(3):
        if "rufer: geläutet" not in out(vm, "run rufer +schublade=treff", timeout=30):
            raise Failed("rufer konnte nicht läuten")
    for _ in range(100):                # Ausgaben eines Hintergrund-Jobs mischen sich in die Prompts
        if (vm.text().count("klingel: es läutet: Hallo von rufer!\n") == 3
                and "klingel: dreimal geläutet, genug" in vm.text()):
            break
        time.sleep(0.1)
    else:
        raise Failed("klingel hat nicht dreimal geläutet")
    time.sleep(0.3)
    vm.line("jobs")                     # das Ende eines Hintergrund-Jobs meldet die Shell vor der nächsten Eingabe
    if "[klingel beendet, Exit-Code 0" not in vm.text():
        raise Failed("klingel endete nicht")
    if not re.search(r"klingel +Handle \(widerrufen\)", out(vm, "ablage treff")):
        raise Failed("das Sendeende von klingel überlebt das Ende seines Jobs")
    if "rufer: keine Klingel" not in out(vm, "run rufer +schublade=treff", timeout=30):
        raise Failed("rufer holt einen Grabstein")
    vm.line("weg briefe/gruss")
    vm.line("weg briefe/")              # mit '/' am Ende: die Schublade selbst
    if "PFAD fehlt" not in out(vm, "run notizbuch +schublade=/"):
        raise Failed("+schublade=/ gibt die Wurzel weiter")
    if re.search(r"briefe/", out(vm, "ablage")):
        raise Failed("weg briefe ging nicht")
    t = out(vm, "speicher")
    if not re.search(r"Ablage: \d+ von 8192 KiB", t):        # Etappe 21: 8 MiB (gelieferte Programme)
        raise Failed("speicher zeigt die Bank der Ablage nicht: %r" % t)
    t = out(vm, "run schubladen +katalog", timeout=60)
    check_schubladen(t)
    vm.expect_not(NO_CRASH)


@test("welt-ablage", "")
def t_welt_ablage(vm):
    """Etappe 18: die Ablage überlebt sichern + Neustart, ohne selbst etwas zu speichern."""
    boot_to_shell(vm)
    vm.line("leg merk/satz Was in der Ablage liegt, bleibt.")
    out(vm, "run notizbuch +schublade", timeout=30)
    if not re.search(r"gesichert: Sicherung Nr\. 1\n", vm.line("sichern")):
        raise Failed("sichern ging nicht")
    vm2 = reboot(vm)
    try:
        vm2.expect(r"Welt aus Sicherung Nr\. 1 wiederhergestellt", 120)
        vm2.expect(r"void> ", 30)
        if "  Was in der Ablage liegt, bleibt.\n" not in out(vm2, "lies merk/satz"):
            raise Failed("die Ablage hat den Neustart nicht überlebt")
        t = out(vm2, "run notizbuch +schublade", timeout=30)
        if "notizbuch: 2. Notiz geschrieben" not in t:
            raise Failed("notizbuch nach dem Neustart: %r" % t[-600:])
        if len(re.findall(r"\bablage\b", out(vm2, "ps"))) != 1:
            raise Failed("nach dem Laden läuft nicht genau eine Ablage")
        vm2.expect_not(NO_CRASH)
    finally:
        vm2.close()


@test("welt-anbau", "")
def t_welt_anbau(vm):
    """Etappe 17: gewachsener Speicher und Job-Bänke überleben sichern + Neustart."""
    boot_to_shell(vm)
    vm.line("run anbau &")
    m = vm.expect(r"anbau: Takt (\d+) \(im gewachsenen Speicher, (\d+) KiB\)\n", 30)
    size = int(m.group(2))
    t = vm.line("sichern")
    if "gesichert: Sicherung Nr. 1" not in t:
        raise Failed("sichern ging nicht: %r" % t[-400:])
    takt = max(int(x) for x in re.findall(r"anbau: Takt (\d+)", vm.text()))
    vm2 = reboot(vm)
    try:
        vm2.expect(r"wiederhergestellt aus Sicherung Nr\. 1", 120)
        vm2.expect(r"void> ", 30)
        m = vm2.expect(r"anbau: Takt (\d+) \(im gewachsenen Speicher, (\d+) KiB\)\n", 30)
        if int(m.group(1)) <= takt - 3 or int(m.group(2)) != size:
            raise Failed("anbau nach dem Laden: Takt %s (vorher %d), %s KiB (vorher %d)" % (
                m.group(1), takt, m.group(2), size))
        t = out(vm2, "speicher")
        if not re.search(r"\[1\] anbau: (\d+) von \d+ KiB", t):
            raise Failed("die Bank des Jobs ist nach dem Laden weg: %r" % t)
        vm2.line("kill 1")
        time.sleep(0.5)
        t = out(vm2, "jobs")
        if "keine Jobs" not in t:
            raise Failed("kill nach dem Laden: %r" % t)
        vm2.expect_not(NO_CRASH)
    finally:
        vm2.close()


@test("jobs", "")
def t_jobs(vm):
    """Etappe 12: run ... &, jobs, kill N; fertige Hintergrund-Jobs werden vor der nächsten Eingabe gemeldet."""
    boot_to_shell(vm)
    vm.line("run zaehler &")
    if "[1] zaehler läuft im Hintergrund" not in vm.text():
        raise Failed("run zaehler & startet nicht im Hintergrund")
    vm.line("jobs")
    if not re.search(r"\[1\] zaehler  läuft seit \d+ ms", vm.text()):
        raise Failed("jobs zeigt den Hintergrund-Job nicht")
    vm.line("run hello")                # Vordergrund, während der Hintergrund-Job weiterläuft
    if not re.search(r"\[hello beendet, Exit-Code 0", vm.text()):
        raise Failed("Vordergrund-Job neben Hintergrund-Job")
    vm.expect(r"zaehler: 5", 30)
    time.sleep(0.3)
    vm.line("")                         # leere Eingabe: davor kommt die Meldung
    if not re.search(r"\[1\] \[zaehler beendet, Exit-Code 5, \d+ ms\]", vm.text()):
        raise Failed("Ende des Hintergrund-Jobs nicht gemeldet")
    vm.line("jobs")
    if "keine Jobs" not in vm.text()[-200:]:
        raise Failed("jobs nach dem Ende nicht leer")
    # kill
    vm.line("run zaehler &")
    vm.line("run zaehler &")
    if "[2] zaehler läuft im Hintergrund" not in vm.text():
        raise Failed("zweiter Hintergrund-Job bekommt nicht Nummer 2")
    vm.line("kill 2")
    if not re.search(r"\[2\] \[zaehler abgebrochen \(kill\)", vm.text()):
        raise Failed("kill 2 nicht gemeldet")
    vm.line("kill 7")
    if "Job 7 gibt es nicht" not in vm.text():
        raise Failed("kill auf einen freien Job")
    vm.line("kill x")
    vm.line("run echo +lesen &")
    if "& und +lesen gehen nicht zusammen" not in vm.text():
        raise Failed("+lesen im Hintergrund wird nicht abgelehnt")
    vm.line("kill 1")
    vm.line("jobs")
    if "keine Jobs" not in vm.text()[-200:]:
        raise Failed("Jobs bleiben nach kill stehen")
    vm.expect_not(NO_CRASH)
    if "Shell abgebrochen" in vm.text():
        raise Failed("die Shell brach ab")


@test("strgc", "")
def t_strgc(vm):
    """Etappe 12: Strg+C beendet den Vordergrund-Job — über das Terminal und über die PS/2-Tastatur."""
    boot_to_shell(vm)
    if not re.search(r"Unterbrechung \(Strg\+C\): lesen *\n", vm.line("rechte")):
        raise Failed("die Shell hat kein Unterbrechungs-Handle")
    # 1. Terminal: Byte 3
    vm.send("run endlos\r")
    vm.expect(r"endlos: rechne ohne Pause", 30)
    time.sleep(0.5)
    vm.send("\x03")
    vm.expect(r"\^C\n  \[endlos abgebrochen \(Strg\+C\), \d+ ms\]", 30)
    vm.expect(r"\nvoid> ", 30)
    # 2. PS/2-Tastatur (QEMU-Monitor): Strg+C als Tastendruck
    vm.send("run endlos\r")
    vm.expect(r"endlos: rechne ohne Pause", 30)
    time.sleep(0.5)
    vm.monitor("sendkey ctrl-c")
    vm.expect(r"\[endlos abgebrochen \(Strg\+C\)", 30)
    vm.expect(r"\nvoid> ", 30)
    # 3. Ein Programm, das gerade auf die Tastatur wartet
    vm.send("run echo +lesen\r")
    vm.expect(r"Wie heißt du\? ", 30)
    vm.send("\x03")
    vm.expect(r"\[echo abgebrochen \(Strg\+C\)", 30)
    vm.expect(r"\nvoid> ", 30)
    # 4a. Strg+C direkt nach dem Tippen (die Shell läuft vielleicht gerade): die Zeile darf nie ausgeführt werden
    for i in range(6):
        vm.send("echo QQ%d" % i)
        time.sleep(0.01 * i)
        vm.send("\x03")
        time.sleep(0.3)
        vm.send("\r")
        time.sleep(0.2)
    vm.line("zeit")
    if re.search(r"\nQQ\d\n", vm.text()):
        raise Failed("eine mit Strg+C verworfene Zeile wurde trotzdem ausgeführt")
    # 4. Strg+C an der Eingabezeile verwirft die Zeile — und trifft den NÄCHSTEN Job nicht
    vm.send("ech")
    time.sleep(0.2)
    vm.send("\x03" * 12)
    vm.expect(r"ech\^C\nvoid> ", 30)
    time.sleep(1.0)
    if vm.text().count("^C\nvoid> ") < 12:
        raise Failed("nicht jedes Strg+C an der Eingabe verwirft die Zeile")
    vm.pos = len(vm.text())
    vm.line("run hello")
    if not re.search(r"\[hello beendet, Exit-Code 0", vm.text()[-400:]):
        raise Failed("ein altes Strg+C hat den nächsten Job beendet")
    # 5. Verschachtelte Shell: sie hat keine Unterbrechung — Strg+C beendet sie als Job der äußeren
    vm.send("run shell +lesen +katalog\r")
    vm.expect(r"void-Shell[^\n]*\nvoid> ", 30)
    vm.send("run endlos\r")
    vm.expect(r"endlos: rechne ohne Pause", 30)
    time.sleep(0.3)
    vm.send("\x03")
    vm.expect(r"\[shell abgebrochen \(Strg\+C\)", 30)
    vm.expect(r"\nvoid> ", 30)
    vm.line("zeit")
    vm.expect_not(NO_CRASH)
    if "Shell abgebrochen" in vm.text():
        raise Failed("die äußere Shell brach ab")


@test("ps", "")
def t_ps(vm):
    """Etappe 12.5: ps zeigt alle Tasks (Taskliste); eine verschachtelte Shell hat keine."""
    boot_to_shell(vm)
    vm.line("run zaehler &")
    t = vm.line("ps")
    me = re.search(r"\n +(\d+) +0  bereit +\d+ ms +\d+  shell   <- diese Shell\n", t)
    if not me:
        raise Failed("ps zeigt die Shell selbst nicht")
    if not re.search(r"\n +\d+ +%s  wartet auf Zeit +\d+ ms +\d+  zaehler\n" % me.group(1), t):
        raise Failed("ps zeigt den Hintergrund-Job (Erzeuger = Shell) nicht")
    if "Taskliste (ps): lesen" not in vm.line("rechte"):
        raise Failed("rechte zeigt die Taskliste nicht")
    vm.line("kill 1")       # sonst mischt sich die Ausgabe von zaehler in die der inneren Shell
    vm.send("run shell +lesen +katalog\r")
    vm.expect(r"void-Shell[^\n]*\nvoid> ", 30)
    if "ps: diese Shell hat keine Taskliste" not in vm.line("ps"):
        raise Failed("die verschachtelte Shell hat eine Taskliste")
    vm.line("ende")
    vm.expect_not(NO_CRASH)


@test("ereignisse", "")
def t_ereignisse(vm):
    """Etappe 12 (Review): Flut von Ereignissen trifft nur den Verursacher; Verklemmung eines Jobs wird
    erkannt; kill und Strg+C nehmen Kinder mit; ende mit laufendem Hintergrund-Job hängt nicht."""
    boot_to_shell(vm)
    vm.line("run flut +katalog &")
    vm.expect(r"flut: 100 Ereignisse bestellt, (\d+) liegen bereit", 30)
    vm.send("run endlos\r")
    vm.expect(r"endlos: rechne ohne Pause", 30)
    time.sleep(0.3)
    vm.send("\x03")
    vm.expect(r"\[endlos abgebrochen \(Strg\+C\)", 30)
    vm.expect(r"\nvoid> ", 30)
    # Verklemmung des Vordergrund-Jobs: die Shell wartet dabei auf Strg+C — trotzdem erkannt
    vm.line("run stau", timeout=60)
    if not re.search(r"stau\.vbc abgebrochen: Verklemmung", vm.text()) or "[stau abgebrochen" not in vm.text():
        raise Failed("Verklemmung des Vordergrund-Jobs nicht erkannt")
    # Strg+C nimmt die Kinder mit: innere Shell mit Hintergrund-Job
    vm.send("run shell +lesen +katalog\r")
    vm.expect(r"void-Shell[^\n]*\nvoid> ", 30)
    vm.line("run endlos &")
    vm.send("\x03")
    vm.expect(r"\[shell abgebrochen \(Strg\+C\)", 30)
    vm.expect(r"\nvoid> ", 30)
    t = vm.line("ps")
    if re.search(r"  endlos\n", t[t.rindex("void> ps"):]):
        raise Failed("endlos lebt als Waise weiter")
    # Wartekreis, während ein Hintergrund-Job rechnet: wird trotzdem aufgelöst
    vm.line("run endlos &")
    vm.line("run kreis +katalog", timeout=60)
    if "kreis: beide abgebrochen, kreis läuft weiter" not in vm.text():
        raise Failed("Wartekreis neben einem rechnenden Hintergrund-Job nicht aufgelöst")
    # Enkel: innere Shell -> starter -> endlos; starter endet. Strg+C beendet die innere Shell — und endlos
    t = vm.line("ps")
    vorher = len(re.findall(r"  endlos\n", t[t.rindex("void> ps"):]))     # der Hintergrund-Job von oben
    vm.send("run shell +lesen +katalog\r")
    vm.expect(r"void-Shell[^\n]*\nvoid> ", 30)
    vm.line("run starter +katalog")
    vm.send("\x03")
    vm.expect(r"\[shell abgebrochen \(Strg\+C\)", 30)
    vm.expect(r"\nvoid> ", 30)
    t = vm.line("ps")
    if len(re.findall(r"  endlos\n", t[t.rindex("void> ps"):])) != vorher:
        raise Failed("endlos (Enkel) lebt nach Strg+C weiter")
    # Ende eines Jobs nimmt mit, was er noch laufen hat (starter -> endlos) — keine Waise in der ersten Shell
    t = vm.line("ps")
    vorher = len(re.findall(r"  endlos\n", t[t.rindex("void> ps"):]))
    vm.line("run starter +katalog")
    t = vm.line("ps")
    if len(re.findall(r"  endlos\n", t[t.rindex("void> ps"):])) != vorher:
        raise Failed("das endlos von starter überlebt das Ende des Jobs")
    # ende mit laufenden Hintergrund-Jobs (flut, endlos)
    vm.line("run endlos &")
    vm.send("ende\r")
    vm.expect(r"Shell beendet\.", 30)
    vm.expect(r"Shell beendet — zurück zur einfachen Eingabe", 30)
    vm.expect_not(NO_CRASH)


@test("step-q", "step=1")
def t_step_q(vm):
    """Schritt-Modus mit q: bootet ohne weiteres Anhalten zu Ende."""
    vm.expect(r"Schritt 1/\d+", 60)
    vm.expect(r"\[Enter/Leertaste\] weiter", 60)     # vorher Getipptes verwirft der Schritt-Modus
    vm.send("q")
    boot_to_shell(vm)


@test("run-echo", "run=echo")
def t_run_echo(vm):
    """Boot-Eintrag run=echo: interaktives Programm vor der Shell."""
    vm.expect(r"echo\.vbc startet", 120)
    vm.expect(r"Wie heißt du\?", 30)
    vm.send("Grace\r")
    vm.expect(r"Hallo, Grace! Schön, dass du da bist", 30)
    vm.expect(r"echo\.vbc beendet, Exit-Code 0", 30)
    boot_to_shell(vm)


@test("memmap", "memmap=full")
def t_memmap(vm):
    """memmap=full: komplette Speicherkarte."""
    vm.expect(r"Speicherkarte \(\d+ Bereiche\)", 60)
    vm.expect(r"Kernel", 10)
    boot_to_shell(vm)


@test("uefi", "", uefi=True, needs=OVMF)
def t_uefi(vm):
    """Start über UEFI-Firmware (OVMF)."""
    vm.expect(r"Firmware: UEFI", 120)
    boot_to_shell(vm)
    vm.expect_not(NO_CRASH)
    # Etappe 14: OVMF legt die BARs anders (oft über 4 GiB) — die Platte muss trotzdem gehen
    if not re.search(r"Platte 0 +virtio-blk, 64 MiB .*MSI-X", vm.text()):
        raise Failed("virtio-blk unter UEFI nicht in Betrieb")
    if "platte_kind endete mit Exit-Code 0" not in vm.text():
        raise Failed("Platten-Vorführung unter UEFI gescheitert")


# ============================================================ Etappe 14: Platte

def disk_bytes(vm, sector, n=512):
    with open(vm.disk, "rb") as f:
        f.seek(sector * 512)
        return f.read(n)


@test("platte", "", disk="fresh8")
def t_platte(vm):
    """Etappe 14: virtio-blk + Vorführung beim Start, notiz schreibt, ein Neustart liest es wieder."""
    boot_to_shell(vm)
    t = vm.text()
    for want in (r"PCI +\d+ Gerät\(e\):.*, virtio-blk,",
                 r"Platte 0 +virtio-blk, 8 MiB \(16384 Sektoren à 512 Byte\), Interrupt über MSI-X",
                 r"platte: 16 Sektoren \(8 KiB\)",
                 r"platte: Spielwiese = slice\(platte, 0, 16\) -> 16 Sektoren",
                 r"platte: Start Nr\. 1 mit dieser Platte",
                 r"platte_kind: meine Platte hat 1 Sektor\(en\), Rechte lesen\n",
                 r'platte_kind: Sektor 0 = "Hallo vom Elternteil, aus Sektor 0 der Spielwiese"',
                 r"platte_kind: Sektor 1 -> -1",
                 r"platte: platte_kind endete mit Exit-Code 0"):
        if not re.search(want, t):
            raise Failed("beim Start fehlt: %r" % want)
    vm.expect_not(NO_CRASH)
    # Der Zähler steht wirklich auf der Platte (Abbild auf dem Host): der Ausschnitt der Vorführung
    # beginnt bei Sektor 8176 (die letzten 16 vor den Sicherungen), der Zähler steht in seinem Sektor 1
    raw = disk_bytes(vm, 8177, 16)
    if raw[:8] != b"VOIDZAHL" or int.from_bytes(raw[8:16], "little") != 1:
        raise Failed("Startzähler steht nicht im Abbild: %r" % raw)
    if "Platte: 8176 Sektoren à 512 Bytes (3 MiB)" not in vm.line("platte"):
        raise Failed("Befehl platte")
    if "Platte: lesen schreiben weitergeben" not in vm.line("rechte"):
        raise Failed("rechte zeigt die Platte nicht")
    if "notiz braucht die Platte" not in vm.line("run notiz"):
        raise Failed("notiz ohne +platte bekam trotzdem eine Platte")
    vm.send("run notiz +platte +lesen\r")
    vm.expect(r"Noch keine Notiz auf dieser Platte\.\nNeue Notiz \(Enter allein = alte behalten\): ", 30)
    vm.send("Hallo Platte, grüß dich\r")
    vm.expect(r"gespeichert — überlebt den Neustart\n", 30)
    vm.expect(r"void> ", 30)
    if "Notiz (zum 1. Mal gelesen): Hallo Platte, grüß dich" not in vm.line("run notiz +platte"):
        raise Failed("notiz liest die eigene Notiz nicht")
    if disk_bytes(vm, 0, 8) != b"VOIDNOTZ" or "grüß dich".encode() not in disk_bytes(vm, 0):
        raise Failed("die Notiz steht nicht in Sektor 0 des Abbilds")
    # Neustart mit derselben Platte
    vm.stop()
    vm2 = Vm(vm.iso, disk=vm.disk)
    try:
        boot_to_shell(vm2)
        if "platte: Start Nr. 2 mit dieser Platte" not in vm2.text():
            raise Failed("Startzähler hat den Neustart nicht überlebt")
        if "Notiz (zum 2. Mal gelesen): Hallo Platte, grüß dich" not in vm2.line("run notiz +platte"):
            raise Failed("Notiz hat den Neustart nicht überlebt")
        vm2.expect_not(NO_CRASH)
        c2 = vm2.com2_text()
        m = re.search(r'"disks":\[\{"sectors":16384,"readonly":false,"msix":true,.*?"writes":(\d+)', c2)
        if not m or int(m.group(1)) == 0:
            raise Failed("Trace-Export: Platte fehlt oder keine Schreibaufträge")
    finally:
        vm2.close()


@test("platte-last", "")
def t_platte_last(vm):
    """Etappe 14: 10 Tasks gleichzeitig auf eigenen Ausschnitten; kill mitten in Aufträgen; ps."""
    boot_to_shell(vm)
    t = vm.line("run plattenlast +katalog +platte", timeout=120)
    if "plattenlast: 10 Kinder fertig, 0 mit Fehlern" not in t:
        raise Failed("plattenlast meldet Fehler oder endete nicht")
    # Im Hintergrund starten und mitten in der Arbeit beenden: laufende Aufträge verwaisen
    # (plattendauer: die Kinder hören nie von selbst auf — unabhängig davon, wie schnell der Rechner ist)
    vm.line("run plattendauer +katalog +platte &")
    for _ in range(50):
        t = vm.line("ps")
        t = t[t.rindex("void> ps"):]
        if "wartet auf Platte" in t and t.count("plattenschleife") == 10:
            break
        time.sleep(0.1)
    else:
        raise Failed("ps zeigt nie alle 10 Kinder und einen Task, der auf die Platte wartet")
    # Fair: zwischen zwei Blicken ist JEDES Kind vorangekommen (keins verhungert beim Warten auf einen Platz)
    def counts(t):
        return {m.group(1): int(m.group(2)) for m in
                re.finditer(r"\n +(\d+) +\d+  [^\n]*? (\d+)  plattenschleife", t)}
    before = counts(t)
    time.sleep(1.0)
    t = vm.line("ps")
    after = counts(t[t.rindex("void> ps"):])
    gain = {k: after.get(k, 0) - before[k] for k in before}
    avg = sum(gain.values()) / max(1, len(gain))
    stuck = [k for k in gain if gain[k] < avg / 5]      # weniger als ein Fünftel des Schnitts
    if len(before) != 10 or stuck:
        raise Failed("Kinder ohne Fortschritt (verhungert?): %s" % stuck)
    vm.line("kill 1")
    for _ in range(100):        # die Meldung kommt als Ereignis, vor oder nach dem Prompt
        if "[1] [plattendauer abgebrochen (kill)" in vm.text():
            break
        time.sleep(0.1)
    else:
        raise Failed("kill 1 hat plattendauer nicht beendet")
    t = vm.line("ps")
    if "plattenschleife" in t[t.rindex("void> ps"):]:
        raise Failed("kill hat nicht alle Kinder mitgenommen")
    # Danach muss alles wieder gehen (verwaiste Plätze wurden frei)
    t = vm.line("run plattenlast +katalog +platte", timeout=120)
    if "plattenlast: 10 Kinder fertig, 0 mit Fehlern" not in t:
        raise Failed("nach kill: plattenlast scheitert (Plätze nicht frei?)")
    vm.expect_not(NO_CRASH)
    # Mehr Aufträge als Plätze: manche mussten warten (Trace-Export am Ende hat die Zahl nicht —
    # aber höchstens 8 dürfen gleichzeitig unterwegs gewesen sein)


@test("platte-grenzen", "")
def t_platte_grenzen(vm):
    """Etappe 14: Grenzfälle — außerhalb, abgeschnitten, Ausschnitte, Widerruf, Rechte."""
    boot_to_shell(vm)
    t = vm.line("run plattenprobe +platte")
    if "FEHLER" in t:
        raise Failed("plattenprobe: " + "; ".join(l.strip() for l in t.splitlines() if "FEHLER" in l))
    if t.count("  ok: ") < 19:
        raise Failed("plattenprobe: nur %d Prüfungen ok" % t.count("  ok: "))
    if not re.search(r"\[Task \d+ plattenprobe(?:\.vbc)? abgebrochen: Handle hat kein Schreibrecht\]", t):
        raise Failed("write ohne Schreibrecht hat nicht abgebrochen")
    vm.expect_not(NO_CRASH)


# ============================================================ Etappe 15: Persistenz

def out(vm, cmd, **kw):
    """Nur die Ausgabe dieses einen Befehls (vm.line liefert die ganze Konsole seit dem Start)."""
    start = len(vm.text())
    t = vm.line(cmd, **kw)
    return t[start:]


@test("welt", "")
def t_welt(vm):
    """Etappe 15: sichern, Neustart — Shell, Jobs, Kanäle laufen weiter; ende -> nächster Start frisch."""
    boot_to_shell(vm)
    if "Sicherung: lesen schreiben" not in vm.line("rechte"):
        raise Failed("die Shell hat keine Sicherung")
    vm.line("run uhrwerk &")
    vm.line("run ballwechsel +katalog &")
    vm.expect(r"uhrwerk: Takt 3\n", 30)
    vm.expect(r"ballwechsel: \d+ Ballwechsel\n", 30)
    t = vm.line("sichern")
    if not re.search(r"gesichert: Sicherung Nr\. 1\n", t):
        raise Failed("sichern meldet keine Sicherung Nr. 1")
    before = vm.text()
    takt = max(int(x) for x in re.findall(r"uhrwerk: Takt (\d+)", before))
    ball = max(int(x) for x in re.findall(r"ballwechsel: (\d+) Ballwechsel", before))
    vm2 = reboot(vm)
    try:
        vm2.expect(r"Welt aus Sicherung Nr\. 1 wiederhergestellt — (\d+) Task\(s\)", 120)
        vm2.expect(r"wiederhergestellt aus Sicherung Nr\. 1 — alles läuft weiter, wo es war\n", 30)
        vm2.expect(r"void> ", 30)
        m = vm2.expect(r"uhrwerk: Takt (\d+)\n", 30)
        if int(m.group(1)) <= takt - 3 or int(m.group(1)) % 3 != 0:
            raise Failed("uhrwerk fängt von vorn an (Takt %s, vorher %d)" % (m.group(1), takt))
        m = vm2.expect(r"ballwechsel: (\d+) Ballwechsel\n", 30)
        if int(m.group(1)) <= ball - 100:
            raise Failed("ballwechsel fängt von vorn an (%s, vorher %d)" % (m.group(1), ball))
        t = out(vm2, "jobs")
        if "uhrwerk" not in t or "ballwechsel" not in t:
            raise Failed("jobs kennt die alten Jobs nicht mehr")
        t = out(vm2, "ps")
        for name in ("shell", "uhrwerk", "ballwechsel", "ballwechsel_kind"):
            if name not in t:
                raise Failed("ps: %s fehlt nach dem Laden" % name)
        # notify-Bindungen haben überlebt: das Ende eines alten Jobs wird gemeldet
        vm2.line("kill 1")
        for _ in range(100):
            if re.search(r"\[1\] \[uhrwerk abgebrochen \(kill\)", vm2.text()):
                break
            time.sleep(0.1)
        else:
            raise Failed("das Ende eines geladenen Jobs wird nicht gemeldet")
        vm2.line("kill 2")
        # die Strg+C-Bindung hat überlebt
        vm2.send("run endlos\r")
        vm2.expect(r"endlos: rechne ohne Pause", 30)
        time.sleep(0.3)
        vm2.send("\x03")
        vm2.expect(r"endlos abgebrochen \(Strg\+C\)", 30)
        vm2.expect_not(NO_CRASH)
        vm2.send("ende\r")
        vm2.expect(r"Shell beendet\.", 30)
        vm3 = reboot(vm2)
        try:
            boot_to_shell(vm3)
            if not re.search(r"Sicherung +Nr\. \d+: die Welt war zu Ende — frischer Start", vm3.text()):
                raise Failed("nach ende: keine Meldung, dass die Welt zu Ende war")
            if "wiederhergestellt" in vm3.text():
                raise Failed("nach ende wurde trotzdem eine Welt geladen")
        finally:
            vm3.close()
    finally:
        vm2.close()


@test("welt-auto", "ckpt=1")
def t_welt_auto(vm):
    """Etappe 15: ckpt=1 sichert von selbst; ohne sichern geht es nach dem Neustart weiter."""
    boot_to_shell(vm)
    vm.line("run uhrwerk &")
    vm.expect(r"uhrwerk: Takt 9\n", 30)
    time.sleep(1.5)                 # mindestens eine Sicherung nach Takt 9 (eine halb geschriebene: die davor)
    vm2 = reboot(vm)
    try:
        boot_to_shell(vm2)
        if not re.search(r"Welt aus Sicherung Nr\. \d+ wiederhergestellt", vm2.text()):
            raise Failed("keine automatische Sicherung geladen")
        m = vm2.expect(r"uhrwerk: Takt (\d+)\n", 30)
        if int(m.group(1)) < 9:
            raise Failed("uhrwerk zählt nicht weiter (Takt %s)" % m.group(1))
        if "uhrwerk" not in out(vm2, "jobs"):
            raise Failed("jobs kennt uhrwerk nicht mehr")
        vm2.expect_not(NO_CRASH)
    finally:
        vm2.close()


@test("welt-platte", "")
def t_welt_platte(vm):
    """Etappe 15: sichern, während 10 Tasks mitten in Platten-Aufträgen stecken — nach dem Laden weiter."""
    boot_to_shell(vm)
    vm.line("run plattendauer +katalog +platte &")
    for _ in range(50):
        if out(vm, "ps").count("plattenschleife") == 10:
            break
        time.sleep(0.1)
    if "Sicherung Nr. 1" not in out(vm, "sichern"):
        raise Failed("sichern")
    vm2 = reboot(vm)
    try:
        boot_to_shell(vm2)
        def counts(t):
            return {m.group(1): int(m.group(2)) for m in
                    re.finditer(r"\n +(\d+) +\d+  [^\n]*? (\d+)  plattenschleife", t)}
        a = counts(out(vm2, "ps"))
        time.sleep(1.0)
        b = counts(out(vm2, "ps"))
        if len(a) != 10 or any(b.get(k, 0) <= a[k] for k in a):
            raise Failed("nach dem Laden kommen nicht alle 10 Platten-Tasks voran: %s -> %s" % (a, b))
        vm2.line("kill 1")
        vm2.line("run plattenlast +katalog +platte", timeout=120)
        if "plattenlast: 10 Kinder fertig, 0 mit Fehlern" not in vm2.text():
            raise Failed("plattenlast nach dem Laden")
        vm2.expect_not(NO_CRASH)
    finally:
        vm2.close()


@test("welt-kaputt", "", disk="fresh8")
def t_welt_kaputt(vm):
    """Etappe 15: die neueste Sicherung ist beschädigt -> die ältere wird geladen; fresh=1 lädt keine."""
    boot_to_shell(vm)
    vm.line("run uhrwerk &")
    if "Sicherung Nr. 1" not in vm.line("sichern"):
        raise Failed("erste Sicherung")
    vm.line("kill 1")
    if "Sicherung Nr. 2" not in vm.line("sichern"):
        raise Failed("zweite Sicherung")
    vm.stop()
    # Nr. 2 liegt in Bereich A (Nr. gerade): Sektor 8192 ist ihr Kopf, ab 8193 der Inhalt
    with open(vm.disk, "r+b") as f:
        f.seek(8193 * 512 + 40)
        b = f.read(1)
        f.seek(8193 * 512 + 40)
        f.write(bytes([b[0] ^ 0xFF]))
    vm2 = Vm(vm.iso, disk=vm.disk)
    try:
        boot_to_shell(vm2)
        if "Nr. 2 ist beschädigt (Prüfsumme) — versuche die ältere" not in vm2.text():
            raise Failed("die beschädigte Sicherung wurde nicht bemerkt")
        if "Welt aus Sicherung Nr. 1 wiederhergestellt" not in vm2.text():
            raise Failed("die ältere Sicherung wurde nicht geladen")
        if "uhrwerk" not in out(vm2, "jobs"):
            raise Failed("in Sicherung Nr. 1 lief uhrwerk noch")
        # Die nächste Sicherung muss in den beschädigten Bereich A — nicht über Nr. 1 in Bereich B
        if "Sicherung Nr. 3" not in out(vm2, "sichern"):
            raise Failed("dritte Sicherung")
        vm2.expect_not(NO_CRASH)
    finally:
        vm2.stop()
    with open(vm.disk, "rb") as f:
        f.seek(8192 * 512)
        head_a = f.read(32)
        f.seek(12288 * 512)
        head_b = f.read(32)
    if int.from_bytes(head_a[24:32], "little") != 3 or int.from_bytes(head_b[24:32], "little") != 1:
        raise Failed("Nr. 3 hat die geladene Nr. 1 überschrieben (A: %d, B: %d)" % (
            int.from_bytes(head_a[24:32], "little"), int.from_bytes(head_b[24:32], "little")))
    vm2.close()
    iso = os.path.join(vm.tmp, "fresh.iso")
    build_iso("fresh=1", iso)
    vm3 = Vm(iso, disk=vm.disk)
    try:
        boot_to_shell(vm3)
        if not re.search(r"Sicherung +nicht geladen \(fresh=1\)", vm3.text()):
            raise Failed("fresh=1 wird nicht gemeldet")
        if "uhrwerk" in out(vm3, "jobs"):
            raise Failed("fresh=1 hat trotzdem die alte Welt geladen")
    finally:
        vm3.close()


def fnv64(b):
    h = 0xcbf29ce484222325
    for x in b:
        h = ((h ^ x) * 0x100000001b3) & 0xFFFFFFFFFFFFFFFF
    return h


def patch_checkpoint(path, area_sector, offset, xor):
    """Ein Byte im Inhalt einer Sicherung verfälschen und beide Prüfsummen passend nachrechnen —
    so kommt der Unsinn an der Prüfsumme vorbei und muss beim Laden selbst auffallen."""
    with open(path, "r+b") as f:
        f.seek(area_sector * 512)
        head = bytearray(f.read(72))
        n = int.from_bytes(head[32:40], "little")
        f.seek((area_sector + 1) * 512)
        body = bytearray(f.read(n))
        body[offset % n] ^= xor
        head[40:48] = fnv64(body).to_bytes(8, "little")
        head[64:72] = fnv64(head[:64]).to_bytes(8, "little")     # Kopf: ... Plattengröße (56), hsum (64)
        f.seek(area_sector * 512)
        f.write(head)
        f.seek((area_sector + 1) * 512)
        f.write(body)


@test("welt-unsinn", "", disk="fresh8")
def t_welt_unsinn(vm):
    """Etappe 15: Inhalt mit gültiger Prüfsumme, aber verfälscht — laden oder ablehnen, nie abstürzen."""
    boot_to_shell(vm)
    vm.line("run ballwechsel +katalog &")
    vm.line("run uhrwerk &")
    vm.expect(r"ballwechsel: \d+ Ballwechsel\n", 30)
    if "Sicherung Nr. 1" not in out(vm, "sichern"):
        raise Failed("sichern")
    vm.stop()
    clean = vm.disk + ".sauber"
    shutil.copy(vm.disk, clean)
    rejected = 0
    for off, xor in ((37, 0x80), (301, 0x01), (1234, 0xFF), (4000, 0x40), (9999, 0x10), (20000, 0x02)):
        shutil.copy(clean, vm.disk)
        patch_checkpoint(vm.disk, 12288, off, xor)      # Nr. 1 liegt in Bereich B
        v = Vm(vm.iso, disk=vm.disk)
        try:
            boot_to_shell(v)
            v.expect_not(NO_CRASH)
            if "nicht ladbar" in v.text():
                rejected += 1
            # in jedem Fall: die Shell lebt und kann arbeiten
            if "hello" not in out(v, "ls"):
                raise Failed("Byte %d verfälscht: Shell arbeitet nicht" % off)
            v.expect_not(NO_CRASH)
        except Failed as e:
            raise Failed("Byte %d ^ %#x: %s" % (off, xor, e))
        finally:
            v.close()
    if rejected == 0:
        raise Failed("keine der Verfälschungen wurde bemerkt")


@test("welt-groesse", "", disk="fresh8")
def t_welt_groesse(vm):
    """Etappe 15: Platte zwischen zwei Starts vergrößert — die Aufteilung stimmt nicht mehr: frisch starten."""
    boot_to_shell(vm)
    vm.line("run uhrwerk &")
    if "Sicherung Nr. 1" not in out(vm, "sichern"):
        raise Failed("sichern")
    vm.stop()
    with open(vm.disk, "r+b") as f:
        f.truncate(16 << 20)
    v = Vm(vm.iso, disk=vm.disk)
    try:
        boot_to_shell(v)
        if "wiederhergestellt" in v.text() or "uhrwerk" in out(v, "jobs"):
            raise Failed("nach der Größenänderung wurde die alte Welt geladen")
        if "Platte: 16368 Sektoren" not in out(v, "platte"):
            raise Failed("neue Aufteilung stimmt nicht")
        v.expect_not(NO_CRASH)
    finally:
        v.close()


@test("platte-nurlesen", "", disk="readonly")
def t_platte_nurlesen(vm):
    """Etappe 14: schreibgeschützte Platte — die Shell bekommt sie nur zum Lesen, nichts bricht ab."""
    boot_to_shell(vm)
    t = vm.text()
    if not re.search(r"Platte 0 +virtio-blk, 64 MiB .*schreibgeschützt", t):
        raise Failed("schreibgeschützt wird nicht gemeldet")
    if "platte: die Platte ist schreibgeschützt" not in t:
        raise Failed("Vorführung beim Start merkt den Schreibschutz nicht")
    if "Platte: lesen weitergeben\n" not in vm.line("rechte"):
        raise Failed("die Shell hat auf der schreibgeschützten Platte ein Schreibrecht")
    vm.expect_not(NO_CRASH)


@test("ohne-platte", "", disk=None)
def t_ohne_platte(vm):
    """Etappe 14: ohne Platte startet alles, die Shell sagt es."""
    boot_to_shell(vm)
    t = vm.text()
    if not re.search(r"Platte +keine \(virtio-blk nicht gefunden\)", t):
        raise Failed("Startmeldung ohne Platte fehlt")
    if "keine Platte — Vorführung übersprungen" not in t:
        raise Failed("Vorführung nicht übersprungen")
    if "keine Platte" not in vm.line("platte"):
        raise Failed("Befehl platte ohne Platte")
    if "+platte: diese Shell hat keine Platte" not in vm.line("run notiz +platte"):
        raise Failed("run +platte ohne Platte")
    vm.expect_not(NO_CRASH)


# Selbsttests: (Name, was in der Ausgabe stehen muss)
CRASHES = [
    ("panic", r"KERNEL PANIC"),
    ("div0", r"CPU-EXCEPTION.*Division durch 0"),
    ("null", r"CPU-EXCEPTION.*Page Fault"),
    ("gpf", r"CPU-EXCEPTION.*General Protection"),
    ("ud", r"CPU-EXCEPTION.*[Uu]ngültige"),
    ("stack", r"CPU-EXCEPTION.*Double Fault[\s\S]*übergelaufen"),
    ("nullcall", r"CPU-EXCEPTION.*Page Fault"),
    ("intpanic", r"KERNEL PANIC"),
    ("istpanic", r"KERNEL PANIC"),
    ("uaf", r"CPU-EXCEPTION.*Page Fault"),
    ("overflow", r"CPU-EXCEPTION.*Page Fault"),
    ("doublefree", r"KERNEL PANIC"),
    ("writeafterfree", r"KERNEL PANIC"),
    ("badfree", r"KERNEL PANIC"),
    ("freelist", r"KERNEL PANIC"),
    ("pmmdoublefree", r"KERNEL PANIC"),
]


def make_crash_test(name, pattern):
    def fn(vm):
        vm.expect(pattern, 120)
        vm.expect(r"Stack-Trace", 30)
        c2 = vm.com2_text()
        if TRACE_END not in c2 or not re.search(r'"crashed":\s*true', c2):
            raise Failed("Trace aus der Panic fehlt auf COM2")
        check_screen(vm, 3)         # die Panic-Meldung steht auch auf dem Bildschirm
    fn.__doc__ = "Selbsttest test=%s: muss mit %s enden, Trace aus der Panic" % (name, pattern)
    return fn


for _n, _p in CRASHES:
    test("crash-" + _n, "test=" + _n)(make_crash_test(_n, _p))


@test("crash-int3", "test=int3")
def t_int3(vm):
    """Breakpoint ist behebbar: Meldung, dann geht der Start weiter."""
    vm.expect(r"Breakpoint, weiter bei", 120)
    boot_to_shell(vm)


@test("exhaust", "test=exhaust")
def t_exhaust(vm):
    """Heap füllen und freigeben: kein Absturz."""
    boot_to_shell(vm, timeout=240)
    vm.expect_not(NO_CRASH)


@test("ticks", "test=ticks")
def t_ticks(vm):
    """Lange Ausgaben (15 kprintf mit je 6 KiB) dürfen keine Timer-Interrupts verschlucken."""
    m = vm.expect(r"Ausgabe-Test: (\d+) ms, (\d+) Timer-Interrupts, erwartet (\d+) -> verloren: (\d+)", 120)
    lost, expected = int(m.group(4)), int(m.group(3))
    lines = re.findall(r"^[a-z]{150}$", vm.text(), re.M)
    if len(lines) != 15 * 40:
        raise Failed("Ausgabe unvollständig: %d von 600 Zeilen angekommen" % len(lines))
    if lost > 1 + expected // 50:       # Messungenauigkeit: höchstens 1 Tick + 2 %
        raise Failed("%d von %d Timer-Interrupts verloren" % (lost, expected))
    boot_to_shell(vm)


@test("nmi", "")
def t_nmi(vm):
    """NMI (QEMU-Monitor "nmi", kommt über LINT1 des Local APIC): Meldung statt Stille."""
    boot_to_shell(vm)
    vm.monitor("nmi")
    vm.expect(r"CPU-EXCEPTION.*NMI", 30)


# ============================================================ Ablauf

# ============================================================ Etappe 19: Netz

GUEST_MAC = bytes.fromhex("525400123456")       # QEMUs erste Netzkarte
GW_MAC = bytes.fromhex("52550a000202")          # so antwortet QEMUs user-Netz für 10.0.2.2
GUEST_IP = bytes([10, 0, 2, 15])
GW_IP = bytes([10, 0, 2, 2])
BCAST = b"\xff" * 6


def inet_sum(b):
    """Internet-Prüfsumme (RFC 1071) — 0 bei einem Paket mit richtiger Prüfsumme darin."""
    if len(b) % 2:
        b += b"\0"
    s = sum((b[i] << 8) | b[i + 1] for i in range(0, len(b), 2))
    while s >> 16:
        s = (s & 0xFFFF) + (s >> 16)
    return (~s) & 0xFFFF


def eth(dst, src, typ, payload):
    return dst + src + typ.to_bytes(2, "big") + payload


def ipv4(src, dst, proto, payload, ident=1, flags=0x4000, ttl=64, good_sum=True):
    h = bytearray(b"\x45\x00" + (20 + len(payload)).to_bytes(2, "big") + ident.to_bytes(2, "big")
                  + flags.to_bytes(2, "big") + bytes([ttl, proto]) + b"\0\0" + src + dst)
    c = inet_sum(bytes(h))
    h[10:12] = (c if good_sum else c ^ 0x5555).to_bytes(2, "big")
    return bytes(h) + payload


def udp(src, dst, sport, dport, data, csum=True, good_sum=True):
    u = bytearray(sport.to_bytes(2, "big") + dport.to_bytes(2, "big") + (8 + len(data)).to_bytes(2, "big") + b"\0\0" + data)
    if csum:
        pseudo = src + dst + b"\0\x11" + len(u).to_bytes(2, "big")
        c = inet_sum(pseudo + bytes(u)) or 0xFFFF
        u[6:8] = (c if good_sum else c ^ 0x00FF).to_bytes(2, "big")
    return bytes(u)


def icmp(typ, code, rest, data, good_sum=True):
    m = bytearray(bytes([typ, code]) + b"\0\0" + rest + data)
    c = inet_sum(bytes(m))
    m[2:4] = (c if good_sum else c ^ 1).to_bytes(2, "big")
    return bytes(m)


def arp(op, sha, spa, tha, tpa):
    return b"\x00\x01\x08\x00\x06\x04" + op.to_bytes(2, "big") + sha + spa + tha + tpa


class Frame:
    """Ein empfangener Rahmen, zerlegt (soweit es IPv4/ARP ist)."""

    def __init__(self, raw):
        self.raw = raw
        self.dst, self.src, self.typ = raw[0:6], raw[6:12], int.from_bytes(raw[12:14], "big")
        self.ip = self.proto = self.l4 = None
        if self.typ == 0x0800 and len(raw) >= 34:
            ihl = (raw[14] & 15) * 4
            total = int.from_bytes(raw[16:18], "big")
            self.ip = raw[14:14 + total]
            self.ip_ok = inet_sum(raw[14:14 + ihl]) == 0
            self.proto = raw[23]
            self.ip_src, self.ip_dst = raw[26:30], raw[30:34]
            self.l4 = raw[14 + ihl:14 + total]

    def is_arp(self, op=None, tpa=None, spa=None):
        if self.typ != 0x0806 or len(self.raw) < 42:
            return False
        a = self.raw[14:]
        return ((op is None or int.from_bytes(a[6:8], "big") == op) and (tpa is None or a[24:28] == tpa)
                and (spa is None or a[14:18] == spa))

    def udp_ok(self):
        pseudo = self.ip_src + self.ip_dst + b"\0\x11" + len(self.l4).to_bytes(2, "big")
        return self.l4[6:8] == b"\0\0" or inet_sum(pseudo + self.l4) == 0


def dhcp_opts(raw):
    """Optionen eines DHCP-Pakets (ab Byte 240) -> {code: bytes}; None, wenn es keins ist."""
    if len(raw) < 240 or raw[236:240] != b"\x63\x82\x53\x63":
        return None
    o, i = {}, 240
    while i < len(raw) and raw[i] != 255:
        if raw[i] == 0:
            i += 1
            continue
        if i + 1 >= len(raw):
            break
        n = raw[i + 1]
        o[raw[i]] = raw[i + 2:i + 2 + n]
        i += 2 + n
    return o


def dhcp_packet(typ, xid, chaddr, yiaddr, lease, dns=GW_IP, extra=b"", flags=0, sid=True):
    m = bytearray(240)
    m[0:4] = b"\x02\x01\x06\x00"
    m[4:8] = xid
    m[10:12] = flags.to_bytes(2, "big")
    m[16:20] = yiaddr
    m[20:24] = GW_IP
    m[28:34] = chaddr
    m[236:240] = b"\x63\x82\x53\x63"
    o = bytes([53, 1, typ]) + (bytes([54, 4]) + GW_IP if sid else b"")
    if typ != 6:
        o += bytes([51, 4]) + lease.to_bytes(4, "big") + bytes([1, 4, 255, 255, 255, 0, 3, 4]) + GW_IP
        o += bytes([6, 4]) + dns
    m += o + extra + b"\xff"
    return bytes(m) + bytes(max(0, 300 - len(m) - 1))


def dns_name(name):
    return b"".join(bytes([len(p)]) + p.encode() for p in name.split(".")) + b"\0"


def dns_rr(name_bytes, typ, ttl, rdata):
    return name_bytes + typ.to_bytes(2, "big") + b"\0\1" + ttl.to_bytes(4, "big") + len(rdata).to_bytes(2, "big") + rdata


class EthPeer:
    """Der andere Endpunkt eines -netdev dgram: Ethernet-Rahmen kommen als UDP-Pakete an. Spielt das
    Gateway 10.0.2.2 — beantwortet ARP und ping, auf UDP-Port 4000 ein Echo mit "zurück: " davor.
    arp_extra: weitere Adressen, für die er ARP beantwortet (ip -> [mac, wie viele Anfragen ignorieren]).
    Etappe 22: auch DHCP-Server (Port 67: vergibt 10.0.2.15, DNS-Server 10.0.2.2, dhcp_lease Sekunden;
    dhcp_nak: die nächste Verlängerung bekommt ein NAK; dhcp_still: antwortet nicht) und DNS-Server
    (Port 53, Namen in dns_antworten: Name -> Funktion(Anfrage, Kennung) -> Liste von Antworten (Bytes,
    Absender-Port) oder ein Wert für dns_einfach). dns_fragen: alle Fragen als (Name, Kennung)."""

    def __init__(self):
        self.dhcp_lease = 3600
        self.dhcp_nak = False
        self.dhcp_still = False
        self.dhcp_nak_alle = False                      # jedes REQUEST bekommt ein NAK
        self.dhcp_ohne_sid = False                      # OFFER ohne Server-Kennung (unbrauchbar)
        self.dhcp_dns = GW_IP
        self.dns_antworten = {}
        self.dns_fragen = []
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(("127.0.0.1", 0))
        self.port = self.sock.getsockname()[1]
        self.qemu_port = free_udp_port()
        self.frames = []
        self.cond = threading.Condition()
        self.arp_extra = {}
        self.closed = False
        threading.Thread(target=self._reader, daemon=True).start()

    def send(self, frame):
        self.sock.sendto(frame, ("127.0.0.1", self.qemu_port))

    def _auto(self, f):
        if f.is_arp(op=1):
            tpa = f.raw[38:42]
            mac = GW_MAC if tpa == GW_IP else None
            if tpa in self.arp_extra:
                e = self.arp_extra[tpa]
                if e[1] > 0:
                    e[1] -= 1           # diese Anfrage überhören (die nächste beantworten)
                else:
                    mac = e[0]
            if mac is not None:
                self.send(eth(f.src, mac, 0x0806, arp(2, mac, tpa, f.raw[22:28], f.raw[28:32])))
        elif f.proto == 1 and f.ip_dst == GW_IP and len(f.l4) >= 8 and f.l4[0] == 8:
            self.send(eth(f.src, GW_MAC, 0x0800, ipv4(GW_IP, f.ip_src, 1, icmp(0, 0, f.l4[4:8], f.l4[8:]))))
        elif f.proto == 17 and len(f.l4) >= 8 and f.l4[2:4] == (67).to_bytes(2, "big"):
            self._dhcp(f)
        elif f.proto == 17 and f.ip_dst == GW_IP and len(f.l4) >= 8 and f.l4[2:4] == (53).to_bytes(2, "big"):
            self._dns(f)
        elif f.proto == 17 and f.ip_dst == GW_IP and len(f.l4) >= 8 and f.l4[2:4] == (4000).to_bytes(2, "big"):
            data = b"zur\xc3\xbcck: " + f.l4[8:]
            self.send(eth(f.src, GW_MAC, 0x0800, ipv4(GW_IP, f.ip_src, 17,
                                                      udp(GW_IP, f.ip_src, 4000, int.from_bytes(f.l4[0:2], "big"), data))))

    def _dhcp(self, f):
        m = f.l4[8:]
        o = dhcp_opts(m)
        if o is None or m[0] != 1 or 53 not in o or self.dhcp_still:
            return
        typ, xid, ciaddr, chaddr = o[53][0], m[4:8], m[12:16], m[28:34]
        antwort = None
        if typ == 1:                                    # DISCOVER -> OFFER
            antwort = dhcp_packet(2, xid, chaddr, GUEST_IP, self.dhcp_lease, sid=not self.dhcp_ohne_sid)
        elif typ == 3 and self.dhcp_nak_alle:
            antwort = dhcp_packet(6, xid, chaddr, bytes(4), 0)
        elif typ == 3 and ciaddr == bytes(4):           # REQUEST nach dem OFFER
            if o.get(54) == GW_IP and o.get(50) == GUEST_IP:
                antwort = dhcp_packet(5, xid, chaddr, GUEST_IP, self.dhcp_lease, dns=self.dhcp_dns)
        elif typ == 3:                                  # verlängern
            if self.dhcp_nak:
                self.dhcp_nak = False
                antwort = dhcp_packet(6, xid, chaddr, bytes(4), 0)
            else:
                antwort = dhcp_packet(5, xid, chaddr, ciaddr, self.dhcp_lease, dns=self.dhcp_dns)
        if antwort is None:
            return
        if ciaddr != bytes(4) and typ == 3:
            self.send(eth(f.src, GW_MAC, 0x0800, ipv4(GW_IP, ciaddr, 17, udp(GW_IP, ciaddr, 67, 68, antwort))))
        else:
            bc = b"\xff" * 4
            self.send(eth(BCAST, GW_MAC, 0x0800, ipv4(GW_IP, bc, 17, udp(GW_IP, bc, 67, 68, antwort))))

    def dhcp_an_gast(self, nachricht, sport=67):
        bc = b"\xff" * 4
        self.send(eth(BCAST, GW_MAC, 0x0800, ipv4(GW_IP, bc, 17, udp(GW_IP, bc, sport, 68, nachricht))))

    def _dns(self, f):
        q = f.l4[8:]
        if len(q) < 17:
            return
        kennung = q[0:2]
        teile, i = [], 12
        while i < len(q) and q[i] != 0:
            teile.append(q[i + 1:i + 1 + q[i]].decode("ascii", "replace"))
            i += 1 + q[i]
        name = ".".join(teile)
        frage = q[12:i + 5]
        sport = int.from_bytes(f.l4[0:2], "big")
        with self.cond:
            self.dns_fragen.append((name, kennung))
        h = self.dns_antworten.get(name)
        if h is None:
            antworten = [(q[0:2] + b"\x81\x83\0\1\0\0\0\0\0\0" + frage, 53)]      # NXDOMAIN
        else:
            antworten = h(frage, kennung)
        for daten, von_port in antworten:
            self.send(eth(f.src, GW_MAC, 0x0800, ipv4(GW_IP, f.ip_src, 17, udp(GW_IP, f.ip_src, von_port, sport, daten))))

    def _reader(self):
        while not self.closed:
            try:
                raw, _ = self.sock.recvfrom(65536)
            except OSError:
                return
            f = Frame(raw)
            try:
                self._auto(f)
            except OSError:
                pass
            with self.cond:
                self.frames.append(f)
                self.cond.notify_all()

    def mark(self):
        with self.cond:
            return len(self.frames)

    def wait(self, pred, since, timeout=5.0, what="Rahmen"):
        deadline = time.time() + timeout
        with self.cond:
            while True:
                for f in self.frames[since:]:
                    if pred(f):
                        return f
                left = deadline - time.time()
                if left <= 0:
                    raise Failed("Partner: kein passender %s in %.0f s" % (what, timeout))
                self.cond.wait(left)

    def none(self, pred, since, timeout=1.0):
        try:
            f = self.wait(pred, since, timeout)
        except Failed:
            return
        raise Failed("Partner: unerwarteter Rahmen %r" % f.raw[:64])

    def close(self):
        self.closed = True
        self.sock.close()


def ping_frame(ident, seq, data, good_sum=True, dst_ip=GUEST_IP):
    return eth(GUEST_MAC, GW_MAC, 0x0800, ipv4(GW_IP, dst_ip, 1, icmp(8, 0, ident.to_bytes(2, "big") + seq.to_bytes(2, "big"),
                                                                     data, good_sum)))


def udp_frame(sport, dport, data, **kw):
    return eth(GUEST_MAC, GW_MAC, 0x0800, ipv4(GW_IP, GUEST_IP, 17, udp(GW_IP, GUEST_IP, sport, dport, data, **kw)))


def expect_echo_reply(peer, since, ident, seq, data):
    f = peer.wait(lambda f: f.proto == 1 and f.l4[0] == 0 and f.l4[4:8] == ident.to_bytes(2, "big") + seq.to_bytes(2, "big"),
                  since, what="Echo-Antwort")
    if not f.ip_ok or inet_sum(f.l4) != 0:
        raise Failed("Echo-Antwort mit falscher Prüfsumme")
    if f.l4[8:] != data or f.ip_dst != GW_IP or f.ip_src != GUEST_IP or f.dst != GW_MAC:
        raise Failed("Echo-Antwort: falscher Inhalt oder Adressen")


def expect_udp(peer, since, sport, dport, data, timeout=5.0):
    f = peer.wait(lambda f: f.proto == 17 and f.l4[0:4] == sport.to_bytes(2, "big") + dport.to_bytes(2, "big"), since,
                  timeout, what="UDP-Datagramm %d->%d" % (sport, dport))
    if not f.ip_ok or not f.udp_ok():
        raise Failed("UDP %d->%d: falsche Prüfsumme" % (sport, dport))
    if f.l4[8:] != data:
        raise Failed("UDP %d->%d: Daten %r statt %r" % (sport, dport, f.l4[8:], data))
    return f


def fuzz_frames(rnd, n):
    """Kaputte, seltsame und fremde Rahmen — der Netz-Dienst muss das alles überleben."""
    out = []
    for i in range(n):
        k = i % 12
        if k == 0:
            out.append(bytes(rnd.getrandbits(8) for _ in range(rnd.randint(14, 1514))))
        elif k == 1:          # kaputter IP-Kopf: zufällige Länge, IHL, Gesamtlänge
            ipb = bytearray(ipv4(GW_IP, GUEST_IP, rnd.choice([1, 17, 6]), bytes(rnd.randint(0, 60))))
            ipb[0] = 0x40 | rnd.randint(0, 15)
            ipb[2:4] = rnd.randint(0, 65535).to_bytes(2, "big")
            out.append(eth(GUEST_MAC, GW_MAC, 0x0800, bytes(ipb[:rnd.randint(0, len(ipb))])))
        elif k == 2:          # Prüfsumme falsch
            out.append(eth(GUEST_MAC, GW_MAC, 0x0800, ipv4(GW_IP, GUEST_IP, 1, icmp(8, 0, b"\0\1\0\1", b"x"), good_sum=False)))
        elif k == 3:          # Teilstücke
            out.append(eth(GUEST_MAC, GW_MAC, 0x0800, ipv4(GW_IP, GUEST_IP, 17, udp(GW_IP, GUEST_IP, 1, 7, b"teil"),
                                                           flags=rnd.choice([0x2000, 0x0001, 0x2010]))))
        elif k == 4:          # UDP mit unmöglicher Länge
            u = bytearray(udp(GW_IP, GUEST_IP, 5, 7, bytes(rnd.randint(0, 40)), csum=False))
            u[4:6] = rnd.choice([0, 1, 7, 9, 65535, len(u) + 1]).to_bytes(2, "big")
            out.append(eth(GUEST_MAC, GW_MAC, 0x0800, ipv4(GW_IP, GUEST_IP, 17, bytes(u))))
        elif k == 5:          # UDP-Prüfsumme falsch, zu groß für eine Nachricht
            out.append(udp_frame(6, 7, b"falsch", good_sum=False))
            out.append(udp_frame(6, 7, bytes(300)))
        elif k == 6:          # ICMP zu kurz, falscher Typ, riesiges Echo
            out.append(eth(GUEST_MAC, GW_MAC, 0x0800, ipv4(GW_IP, GUEST_IP, 1, b"\x08\x00\xf7")))
            out.append(eth(GUEST_MAC, GW_MAC, 0x0800, ipv4(GW_IP, GUEST_IP, 1, icmp(rnd.randint(9, 255), 0, b"abcd", b""))))
            out.append(ping_frame(0x4444, i, bytes(1472)))
        elif k == 7:          # ARP-Unsinn
            a = bytearray(arp(rnd.randint(0, 5), bytes(rnd.getrandbits(8) for _ in range(6)),
                              bytes([10, 0, 2, rnd.randint(16, 250)]), bytes(6), GUEST_IP))
            if rnd.random() < 0.5:
                a[4] = rnd.randint(0, 9)
            out.append(eth(BCAST, GW_MAC, 0x0806, bytes(a[:rnd.randint(0, len(a))])))
        elif k == 8:          # für jemand anderen / an eine Gruppe
            out.append(eth(bytes.fromhex("020000000099"), GW_MAC, 0x0800, ipv4(GW_IP, GUEST_IP, 1, icmp(8, 0, b"\0\1\0\1", b""))))
            out.append(eth(bytes.fromhex("01005e000001"), GW_MAC, 0x0800, ipv4(GW_IP, GUEST_IP, 17, udp(GW_IP, GUEST_IP, 1, 7, b"g"))))
        elif k == 9:          # an alle: UDP ja (kein "unerreichbar"), ping nein
            out.append(eth(BCAST, GW_MAC, 0x0800, ipv4(GW_IP, b"\xff" * 4, 17, udp(GW_IP, b"\xff" * 4, 9, 99, b"bc"))))
            out.append(eth(BCAST, GW_MAC, 0x0800, ipv4(GW_IP, b"\xff" * 4, 1, icmp(8, 0, b"\0\2\0\2", b""))))
        elif k == 10:         # fremde Typen, IPv6
            out.append(eth(GUEST_MAC, GW_MAC, rnd.choice([0x86DD, 0x88CC, 0x0805, 0xFFFF]), bytes(rnd.randint(0, 100))))
        else:                 # kürzer als ein Ethernet-Kopf (aber nicht leer: ein Paket mit 0 Bytes legt QEMUs
                              # dgram-Netz für immer still — virtio-net nimmt "0 Bytes" an, QEMU liest das als
                              # "später noch einmal". Echte Ethernet-Rahmen sind nie leer.)
            out.append(bytes(rnd.getrandbits(8) for _ in range(rnd.randint(1, 13))))
    return out


def check_netz_boot(t, gateway_mac="52:55:0a:00:02:02"):
    for want in ["netzkarte: MAC 52:54:00:12:34:56 — der Kernel kann nur Rahmen senden und empfangen\n",
                 "netzkarte: ARP — 10.0.2.2 ist %s" % gateway_mac,
                 "[Task ", "netzkarte_kind.vbc abgebrochen: Handle hat kein Schreibrecht]",
                 "netzkarte: das Kind wollte ohne Schreibrecht senden — abgebrochen\n"]:
        if want not in t:
            raise Failed("netzkarte beim Start: %r fehlt" % want)


@test("netz", "", net="user")
def t_netz(vm):
    """Etappe 19: QEMUs user-Netz — ping zum Gateway, UDP-Echo vom Rechner, sende, +netz=PORT, sichern."""
    boot_to_shell(vm)
    check_netz_boot(vm.text())
    if "Netz-Zugang (alle Ports, ping): schreiben weitergeben" not in out(vm, "rechte"):
        raise Failed("rechte: die Shell hat keinen Netz-Zugang")
    if re.search(r"Netzkarte", out(vm, "rechte")):
        raise Failed("die Shell hat die Netzkarte noch selbst")
    # Etappe 22: die Adresse kommt von QEMUs DHCP-Server, bevor die Shell ihren Prompt zeigt
    boot = vm.text()
    m = re.search(r"dhcp: Adresse 10\.0\.2\.15/24, Gateway 10\.0\.2\.2, DNS 10\.0\.2\.3 — für 86400 s \(von 10\.0\.2\.2\)\n", boot)
    if not m or m.start() > boot.find("void-Shell."):
        raise Failed("dhcp beim Start: %r" % boot[-600:])
    if "Namen-Zugang (DNS): schreiben weitergeben" not in out(vm, "rechte"):
        raise Failed("rechte: die Shell hat keinen Namen-Zugang")
    t = out(vm, "netz")
    if "Netz: 10.0.2.15/24, Gateway 10.0.2.2, DNS 10.0.2.3, MAC 52:54:00:12:34:56" not in t:
        raise Failed("netz: %r" % t)
    if "DNS-Server 10.0.2.3; 0 Frage(n)" not in out(vm, "dns"):
        raise Failed("dns: der Dienst kennt den Server nicht")
    if "2 Port(s) offen" not in t:
        raise Failed("netz: nicht genau 2 Ports offen (dhcp: 68, dns): %r" % t)
    t = out(vm, "ping 10.0.2.2 2", timeout=30)
    if len(re.findall(r"Antwort von 10\.0\.2\.2: Folge \d, \d+,\d{3} ms", t)) != 2 or "2 gesendet, 2 Antwort(en)" not in t:
        raise Failed("ping 10.0.2.2: %r" % t)
    t = out(vm, "ping 10.0.2.99 1", timeout=30)        # dort antwortet niemand (nicht einmal ARP)
    if "Folge 1: keine Antwort" not in t or "1 gesendet, 0 Antwort(en)" not in t:
        raise Failed("ping ins Leere: %r" % t)
    if "10.0.2: kein gültiger Name" not in out(vm, "ping 10.0.2"):
        raise Failed("ping mit kaputter Adresse")
    # Rechte: ohne +netz kein Netz, +netz=8 erlaubt Port 7 nicht
    if "widerhall: kein Netz" not in out(vm, "run widerhall", timeout=30):
        raise Failed("widerhall ohne +netz hat Netz")
    if "widerhall: Port 7 — kein Recht" not in out(vm, "run widerhall +netz=8", timeout=30):
        raise Failed("widerhall mit +netz=8 durfte Port 7 öffnen")
    vm.line("run widerhall +netz=7 &")
    vm.expect(r"widerhall: hört auf UDP-Port 7", 30)
    if "Port ist schon belegt" not in out(vm, "run widerhall +netz=7", timeout=30):
        raise Failed("ein zweiter widerhall bekam Port 7 auch")
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.settimeout(5)
    try:
        for msg in (b"hallo void", "Grüße".encode(), bytes(range(200))):
            s.sendto(msg, ("127.0.0.1", vm.udp_port))
            data, _ = s.recvfrom(2048)
            if data != msg:
                raise Failed("UDP-Echo: %r statt %r" % (data, msg))
    except socket.timeout:
        raise Failed("UDP-Echo: keine Antwort vom Gast")
    finally:
        s.close()
    vm.expect(r"widerhall: 10 Bytes von 10\.0\.2\.2:\d+ zurück", 10)
    # Gast -> Rechner: sende an einen UDP-Port des Rechners (QEMU leitet 10.0.2.2 an 127.0.0.1 weiter)
    h = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    h.bind(("127.0.0.1", 0))
    h.settimeout(10)
    got = []

    def antwort():
        try:
            data, addr = h.recvfrom(2048)
            got.append(data)
            h.sendto(b"antwort vom Rechner", addr)
        except OSError:
            pass
    th = threading.Thread(target=antwort, daemon=True)
    th.start()
    t = out(vm, "sende 10.0.2.2:%d hallo vom Gast" % h.getsockname()[1], timeout=30)
    th.join(5)
    h.close()
    if got != [b"hallo vom Gast"]:
        raise Failed("sende: der Rechner bekam %r" % got)
    if not re.search(r"Antwort von 10\.0\.2\.2:%d: antwort vom Rechner" % 0 + r"|Antwort von 10\.0\.2\.2:\d+: antwort vom Rechner", t):
        raise Failed("sende: keine Antwort gezeigt: %r" % t)
    if "sende ZIEL:PORT" not in out(vm, "sende 10.0.2.2 ohne-port"):
        raise Failed("sende ohne Port")
    t = out(vm, "speicher")
    if not re.search(r"Netz-Dienste \(netz, dhcp, dns\): \d+ von 1024 KiB", t):
        raise Failed("speicher zeigt die Bank des Netz-Dienstes nicht: %r" % t)
    t = out(vm, "ps")
    for d in ("netz", "dhcp", "dns"):
        if len(re.findall(r"\b%s\b" % d, t)) != 1:
            raise Failed("ps: nicht genau ein %s: %r" % (d, t))
    # Persistenz: Netz-Dienst und widerhall laufen nach dem Neustart weiter
    if not re.search(r"gesichert: Sicherung Nr\. \d+\n", vm.line("sichern")):
        raise Failed("sichern ging nicht")
    vm2 = reboot(vm)
    try:
        vm2.expect(r"Welt aus Sicherung Nr\. \d+ wiederhergestellt", 120)
        vm2.expect(r"void> ", 30)
        t = out(vm2, "ping 10.0.2.2 1", timeout=30)
        if "1 gesendet, 1 Antwort(en)" not in t:
            raise Failed("ping nach dem Neustart: %r" % t)
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.settimeout(5)
        try:
            s.sendto(b"noch da?", ("127.0.0.1", vm2.udp_port))
            if s.recvfrom(2048)[0] != b"noch da?":
                raise Failed("UDP-Echo nach dem Neustart falsch")
        except socket.timeout:
            raise Failed("widerhall antwortet nach dem Neustart nicht")
        finally:
            s.close()
        t = out(vm2, "ps")
        for d in ("netz", "dhcp", "dns"):
            if len(re.findall(r"\b%s\b" % d, t)) != 1:
                raise Failed("nach dem Laden läuft nicht genau ein %s: %r" % (d, t))
        if "Netz: 10.0.2.15/24, Gateway 10.0.2.2, DNS 10.0.2.3" not in out(vm2, "netz"):
            raise Failed("nach dem Laden: keine Adresse mehr")
        if "DNS-Server 10.0.2.3" not in out(vm2, "dns"):
            raise Failed("nach dem Laden: der DNS-Dienst antwortet nicht")
        vm2.expect_not(NO_CRASH)
        vm2.expect_not(r"netz\.vbc abgebrochen")
    finally:
        vm2.close()


@test("welt-frist", "")
def t_welt_frist(vm):
    """Etappe 19: recv_for — die Frist eines wartenden Tasks übersteht sichern + Neustart."""
    boot_to_shell(vm)
    t = out(vm, "run geduld", timeout=30)
    if not re.search(r"geduld: recv_for -> -3 nach 3\d{3} ms", t) or "[geduld beendet, Exit-Code 0" not in t:
        raise Failed("geduld: %r" % t[-400:])
    seit = len(vm.text())
    vm.line("run geduld &")
    warte_im_text(vm, r"geduld: warte 3 s", seit)     # kann vor oder nach dem Prompt kommen
    if not re.search(r"gesichert: Sicherung Nr\. \d+\n", vm.line("sichern")):
        raise Failed("sichern ging nicht")
    vm2 = reboot(vm)
    try:
        vm2.expect(r"Welt aus Sicherung Nr\. \d+ wiederhergestellt", 120)
        vm2.expect(r"geduld: recv_for -> -3 nach 3\d{3} ms", 30)
        vm2.send("\r")
        vm2.expect(r"\[geduld beendet, Exit-Code 0", 30)
        vm2.expect_not(NO_CRASH)
    finally:
        vm2.close()


def dhcp_vom_gast(typ, ciaddr=None):
    def passt(f):
        if f.proto != 17 or len(f.l4) < 8 or f.l4[2:4] != (67).to_bytes(2, "big"):
            return False
        o = dhcp_opts(f.l4[8:])
        return (o is not None and 53 in o and o[53][:1] == bytes([typ])
                and (ciaddr is None or f.l4[8 + 12:8 + 16] == ciaddr))
    return passt


@test("dhcp", "", net="dgram")
def t_dhcp(vm):
    """Etappe 22: DHCP gegen einen Partner — erwerben, verlängern, NAK, ablaufen, Fälschungen."""
    import random
    peer = vm.peer
    peer.dhcp_lease = 8                                 # T1 = 4 s, T2 = 7 s
    boot_to_shell(vm)
    if "dhcp: Adresse 10.0.2.15/24, Gateway 10.0.2.2, DNS 10.0.2.2 — für 8 s (von 10.0.2.2)" not in vm.text():
        raise Failed("dhcp beim Start: %r" % vm.text()[-500:])
    d = peer.wait(dhcp_vom_gast(1), 0, what="DISCOVER")
    m, o = d.l4[8:], dhcp_opts(d.l4[8:])
    if (d.ip_src != bytes(4) or d.ip_dst != b"\xff" * 4 or d.dst != BCAST or d.l4[0:2] != (68).to_bytes(2, "big")
            or not d.udp_ok() or m[0] != 1 or m[10:12] != b"\x80\x00" or m[28:34] != GUEST_MAC or len(m) < 300
            or not {1, 3, 6, 51} <= set(o.get(55, b""))):
        raise Failed("DISCOVER falsch: %r" % m[:64])
    r = peer.wait(dhcp_vom_gast(3, bytes(4)), 0, what="REQUEST")
    o = dhcp_opts(r.l4[8:])
    if o.get(50) != GUEST_IP or o.get(54) != GW_IP or r.l4[8 + 4:8 + 8] != m[4:8]:
        raise Failed("REQUEST falsch: %r" % o)
    # nach T1: verlängern — direkt beim Server, mit der eigenen Adresse
    f = peer.wait(dhcp_vom_gast(3, GUEST_IP), peer.mark(), timeout=8, what="Verlängerung")
    o = dhcp_opts(f.l4[8:])
    if f.ip_dst != GW_IP or f.ip_src != GUEST_IP or f.dst != GW_MAC or 50 in o or 54 in o:
        raise Failed("Verlängerung falsch: %r %r" % (f.ip_dst, o))
    # Fälschungen und Unsinn an Port 68: nichts davon darf die Adresse nehmen
    xid = f.l4[8 + 4:8 + 8]
    peer.dhcp_an_gast(dhcp_packet(6, bytes([xid[0] ^ 1]) + xid[1:], GUEST_MAC, bytes(4), 0))   # NAK, fremde Kennung
    peer.dhcp_an_gast(dhcp_packet(6, xid, GUEST_MAC, bytes(4), 0), sport=66)                   # NAK, falscher Port
    peer.dhcp_an_gast(dhcp_packet(6, xid, bytes(6), bytes(4), 0))                             # NAK, andere Karte
    kaputt = bytearray(dhcp_packet(5, xid, GUEST_MAC, bytes([10, 0, 2, 66]), 8))
    kaputt[241] = 200                                                                       # Option ragt hinaus
    peer.dhcp_an_gast(bytes(kaputt[:250]))
    rnd = random.Random(22)
    for _ in range(40):
        peer.dhcp_an_gast(bytes(rnd.getrandbits(8) for _ in range(rnd.randrange(0, 600))))
    t = out(vm, "netz")
    if "Netz: 10.0.2.15/24" not in t:
        raise Failed("nach den Fälschungen: %r" % t)
    # NAK bei der nächsten Verlängerung: Adresse weg, dann von vorn
    seit = len(vm.text())
    peer.dhcp_dns = bytes([224, 0, 0, 251])             # unbrauchbar: die Adresse nehmen, den DNS-Server nicht
    peer.dhcp_nak = True
    warte_im_text(vm, r"dhcp: der Server will die Adresse nicht mehr verlängern — keine Adresse mehr\n", seit, 15)
    warte_im_text(vm, r"keine Adresse mehr\n(.|\n)*dhcp: Adresse 10\.0\.2\.15/24, Gateway 10\.0\.2\.2, DNS 0\.0\.0\.0", seit, 20)
    seit = len(vm.text())
    peer.dhcp_dns = GW_IP                               # die nächste Verlängerung bringt ihn: übernommen
    warte_im_text(vm, r"dhcp: Adresse 10\.0\.2\.15/24, Gateway 10\.0\.2\.2, DNS 10\.0\.2\.2", seit, 15)
    # der Server schweigt: erst beim Server, ab T2 bei allen fragen — dann ist die Adresse abgelaufen
    seit = len(vm.text())
    m0 = peer.mark()
    peer.dhcp_still = True
    warte_im_text(vm, r"dhcp: die Adresse ist abgelaufen — keine Adresse mehr\n", seit, 20)
    peer.wait(lambda f: dhcp_vom_gast(3, GUEST_IP)(f) and f.ip_dst == b"\xff" * 4, m0, timeout=1, what="REQUEST an alle (T2)")
    if "Netz: noch keine Adresse (DHCP)" not in out(vm, "netz"):
        raise Failed("netz ohne Adresse")
    if "Folge 1: das Netz hat noch keine Adresse (DHCP)" not in out(vm, "ping 10.0.2.2 1", timeout=30):
        raise Failed("ping ohne Adresse")
    if "kein DNS-Server bekannt" not in out(vm, "dns gw.test", timeout=30):
        raise Failed("dns ohne Adresse")
    m0 = peer.mark()
    if "sende: das Netz hat noch keine Adresse (DHCP)" not in out(vm, "sende 10.0.2.2:4000 da?", timeout=30):
        raise Failed("sende ohne Adresse")
    peer.none(lambda f: f.proto == 17 and f.l4[2:4] == (4000).to_bytes(2, "big"), m0)
    # unbrauchbare Server: der Client hält Abstand (Fund aus dem Test: über 1000 Pakete in 20 s)
    for art in ("dhcp_nak_alle", "dhcp_ohne_sid"):
        setattr(peer, art, True)
        peer.dhcp_still = False
        m0 = peer.mark()
        time.sleep(8)
        n = sum(1 for f in peer.frames[m0:] if dhcp_vom_gast(1)(f) or dhcp_vom_gast(3)(f))
        peer.dhcp_still = True
        setattr(peer, art, False)
        if n > 8:
            raise Failed("%s: %d DHCP-Pakete in 8 s" % (art, n))
    # der Server ist wieder da
    seit = len(vm.text())
    peer.dhcp_still = False
    peer.dhcp_lease = 3600
    warte_im_text(vm, r"dhcp: Adresse 10\.0\.2\.15/24, Gateway 10\.0\.2\.2, DNS 10\.0\.2\.2 — für 3600 s", seit, 40)
    if "1 gesendet, 1 Antwort(en)" not in out(vm, "ping 10.0.2.2 1", timeout=30):
        raise Failed("ping mit neuer Adresse")
    t = out(vm, "run netzprobe +netz", timeout=60)
    if "[netzprobe beendet, Exit-Code 0" not in t:
        raise Failed("netzprobe (ein Zugang darf die Adresse nicht setzen): %r" % t[-400:])
    vm.expect_not(NO_CRASH)


def dns_a(adresse, ttl=60):
    return lambda frage, k: [(k + b"\x81\x80\0\1\0\1\0\0\0\0" + frage + dns_rr(b"\xc0\x0c", 1, ttl, bytes(adresse)), 53)]


@test("dns", "", net="dgram")
def t_dns(vm):
    """Etappe 22: DNS gegen einen Partner — CNAME, Zeiger, Fehler, Fälschungen, Gedächtnis, +namen."""
    peer = vm.peer
    ant = peer.dns_antworten
    ant["gw.test"] = dns_a(GW_IP)
    ant["a.test"] = dns_a([10, 9, 8, 7], 300)

    def cname(frage, k):
        q = k + b"\x81\x80\0\1\0\2\0\0\0\0" + frage
        ziel = len(q) + 12                              # dort beginnt der Name im CNAME
        return [(q + dns_rr(b"\xc0\x0c", 5, 100, dns_name("x.test"))
                 + dns_rr(bytes([0xC0 | (ziel >> 8), ziel & 255]), 1, 30, bytes([10, 1, 2, 3])), 53)]
    ant["c.test"] = cname
    ant["leer.test"] = lambda frage, k: [(k + b"\x81\x80\0\1\0\0\0\0\0\0" + frage, 53)]
    ant["still.test"] = lambda frage, k: []

    def kaputt(frage, k):                               # ein Zeiger auf sich selbst
        q = k + b"\x81\x80\0\1\0\1\0\0\0\0" + frage
        return [(q + bytes([0xC0 | (len(q) >> 8), len(q) & 255]) + b"\0\1\0\1\0\0\0\x3c\0\4\1\2\3\4", 53)]
    ant["kaputt.test"] = kaputt

    def falsch(frage, k):                               # erst Fälschungen, dann die echte Antwort
        def a(kk, fr, adr):
            return kk + b"\x81\x80\0\1\0\1\0\0\0\0" + fr + dns_rr(b"\xc0\x0c", 1, 60, bytes(adr))
        return [(a(bytes([k[0], k[1] ^ 1]), frage, [6, 6, 6, 6]), 53),             # falsche Kennung
                (a(k, frage, [6, 6, 6, 7]), 54),                                     # falscher Port
                (a(k, dns_name("gw.test") + b"\0\1\0\1", [6, 6, 6, 8]), 53),        # fremde Frage
                (a(k, frage, [10, 7, 7, 7]), 53)]
    ant["falsch.test"] = falsch
    ant["gross.test"] = lambda frage, k: [(k + b"\x81\x80\0\1\0\1\0\0\0\0" + dns_name("GROSS.Test") + b"\0\1\0\1"
                                           + dns_rr(b"\xc0\x0c", 1, 60, bytes([10, 4, 4, 4])), 53)]

    def viele(frage, k):                                # über 1000 Bytes: eine Nachricht bis 1536 Bytes
        rauschen = b"".join(dns_rr(dns_name("rauschen%d.test" % i), 1, 60, bytes([10, 0, 0, i])) for i in range(40))
        q = k + b"\x81\x80\0\1" + (41).to_bytes(2, "big") + b"\0\0\0\0" + frage
        return [(q + rauschen + dns_rr(b"\xc0\x0c", 1, 60, bytes([10, 5, 5, 5])), 53)]
    ant["viele.test"] = viele
    ant["alle.test"] = dns_a([255, 255, 255, 255])     # kein Ziel: übergehen
    boot_to_shell(vm)
    for frage, erwartet in [("gw.test", "gw.test ist 10.0.2.2 (gilt noch 60 s)"),
                            ("A.Test.", "A.Test. ist 10.9.8.7 (gilt noch 300 s)"),
                            ("c.test", "c.test ist 10.1.2.3 (gilt noch 30 s)"),
                            ("gibts.nicht", "gibts.nicht: den Namen gibt es nicht"),
                            ("leer.test", "leer.test: der Name hat keine IPv4-Adresse"),
                            ("kaputt.test", "kaputt.test: der DNS-Server meldet einen Fehler"),
                            ("falsch.test", "falsch.test ist 10.7.7.7"),
                            ("gross.test", "gross.test ist 10.4.4.4"),
                            ("viele.test", "viele.test ist 10.5.5.5"),
                            ("a..b", "a..b: kein gültiger Name"),
                            ("x" * 64 + ".test", "kein gültiger Name"),
                            ("alle.test", "alle.test: der Name hat keine IPv4-Adresse"),
                            ("still.test", "still.test: der DNS-Server antwortet nicht")]:
        t = out(vm, "dns " + frage, timeout=30)
        if erwartet not in t:
            raise Failed("dns %s: %r" % (frage, t))
    fragen = [n for n, _ in peer.dns_fragen]
    if fragen.count("still.test") != 3 or fragen.count("a.test") != 1 or "a..b" in fragen:
        raise Failed("Fragen beim Server: %r" % fragen)
    if len({k for _, k in peer.dns_fragen}) < len(peer.dns_fragen) - 3:
        raise Failed("Kennungen wiederholen sich: %r" % peer.dns_fragen)
    q = peer.wait(lambda f: f.proto == 17 and f.l4[2:4] == (53).to_bytes(2, "big"), 0, what="DNS-Frage")
    if int.from_bytes(q.l4[0:2], "big") in (49152, 49153) or q.l4[8 + 2:8 + 6] != b"\x01\x00\x00\x01":
        raise Failed("DNS-Frage: Port nicht zufällig oder Kopf falsch: %r" % q.l4[:20])
    # Gedächtnis: a.test und gibts.nicht fragt er nicht noch einmal
    if not re.search(r"a\.test ist 10\.9\.8\.7 \(gilt noch (2\d\d|300) s\)", out(vm, "dns a.test")):
        raise Failed("a.test aus dem Gedächtnis")
    out(vm, "dns gibts.nicht")
    fragen = [n for n, _ in peer.dns_fragen]
    if fragen.count("a.test") != 1 or fragen.count("gibts.nicht") != 1:
        raise Failed("das Gedächtnis fragt doch: %r" % fragen)
    if not re.search(r"DNS-Server 10\.0\.2\.2; \d+ Frage\(n\), davon 2 aus dem Gedächtnis; 0 unterwegs", out(vm, "dns")):
        raise Failed("dns-Stand: %r" % out(vm, "dns"))
    # Namen in ping und sende
    t = out(vm, "ping gw.test 1", timeout=30)
    if "gw.test ist 10.0.2.2" not in t or "1 gesendet, 1 Antwort(en)" not in t:
        raise Failed("ping gw.test: %r" % t)
    if "Antwort von 10.0.2.2:4000: zurück: hallo" not in out(vm, "sende gw.test:4000 hallo", timeout=30):
        raise Failed("sende gw.test")
    if "nirgends.test: den Namen gibt es nicht" not in out(vm, "sende nirgends.test:4000 hallo", timeout=30):
        raise Failed("sende an einen unbekannten Namen")
    # +namen
    if "namenprobe: kein Namen-Zugang" not in out(vm, "run namenprobe", timeout=30):
        raise Failed("namenprobe ohne +namen")
    t = out(vm, "run namenprobe +namen", timeout=60)
    if "namenprobe: gw.test ist 10.0.2.2" not in t or "[namenprobe beendet, Exit-Code 0" not in t:
        raise Failed("namenprobe +namen: %r" % t[-400:])
    if "gw.test ist 10.0.2.2" not in out(vm, "dns gw.test"):
        raise Failed("der DNS-Dienst nach namenprobe")
    vm.expect_not(NO_CRASH)


@test("netz-partner", "", net="dgram")
def t_netz_partner(vm):
    """Etappe 19: ein Partner aus rohen Rahmen — ARP, ping, unerreichbar, UDP-Prüfsummen, Fuzzing."""
    import random
    peer = vm.peer
    boot_to_shell(vm)
    check_netz_boot(vm.text())
    # ARP: wer hat 10.0.2.15?
    m = peer.mark()
    peer.send(eth(BCAST, GW_MAC, 0x0806, arp(1, GW_MAC, GW_IP, bytes(6), GUEST_IP)))
    f = peer.wait(lambda f: f.is_arp(op=2, spa=GUEST_IP), m, what="ARP-Antwort")
    if f.raw[22:28] != GUEST_MAC or f.raw[32:38] != GW_MAC or f.dst != GW_MAC:
        raise Failed("ARP-Antwort mit falschen Adressen")
    # ping den Gast — die Antwort kommt vom Netz-Dienst (VL), nicht vom Kernel
    m = peer.mark()
    data = bytes(range(56))
    peer.send(ping_frame(0x1234, 1, data))
    expect_echo_reply(peer, m, 0x1234, 1, data)
    m = peer.mark()
    peer.send(ping_frame(0x1234, 2, bytes(1472)))       # größtes Echo ohne Teilstücke
    expect_echo_reply(peer, m, 0x1234, 2, bytes(1472))
    m = peer.mark()
    peer.send(ping_frame(0x1234, 3, b"x", good_sum=False))
    peer.none(lambda f: f.proto == 1 and f.l4[0] == 0 and f.l4[6:8] == b"\0\3", m)
    # UDP an einen Port, an dem niemand hört: "Port nicht erreichbar" mit dem alten Kopf darin
    m = peer.mark()
    peer.send(udp_frame(5000, 9, b"jemand da?"))
    f = peer.wait(lambda f: f.proto == 1 and f.l4[0] == 3 and f.l4[1] == 3, m, what="ICMP unerreichbar")
    if inet_sum(f.l4) != 0 or f.l4[8 + 9] != 17 or f.l4[8 + 20 + 2:8 + 20 + 4] != (9).to_bytes(2, "big"):
        raise Failed("ICMP unerreichbar: Inhalt falsch")
    # widerhall auf Port 7
    vm.line("run widerhall +netz=7 &")
    vm.expect(r"widerhall: hört auf UDP-Port 7", 30)
    m = peer.mark()
    peer.send(udp_frame(5001, 7, b"echo?"))
    expect_udp(peer, m, 7, 5001, b"echo?")
    m = peer.mark()
    peer.send(udp_frame(5002, 7, b"ohne summe", csum=False))
    expect_udp(peer, m, 7, 5002, b"ohne summe")
    m = peer.mark()
    peer.send(udp_frame(5003, 7, b"falsche summe", good_sum=False))
    peer.none(lambda f: f.proto == 17 and f.l4[2:4] == (5003).to_bytes(2, "big"), m)
    m = peer.mark()
    peer.send(udp_frame(5004, 7, bytes(1472)))          # das größte ohne Teilstücke (eine Nachricht: 1536 Bytes)
    expect_udp(peer, m, 7, 5004, bytes(1472))
    # Gast -> Partner: sende und ping aus der Shell
    t = out(vm, "sende 10.0.2.2:4000 hallo", timeout=30)
    if not re.search(r"Antwort von 10\.0\.2\.2:4000: zurück: hallo", t):
        raise Failed("sende: %r" % t)
    t = out(vm, "ping 10.0.2.2 1", timeout=30)
    if "1 gesendet, 1 Antwort(en)" not in t:
        raise Failed("ping aus der Shell: %r" % t)
    # Absender "an alle": keine Antwort (RFC 1122) — sonst ginge die Antwort an alle (Review-Fund)
    m = peer.mark()
    peer.send(eth(GUEST_MAC, GW_MAC, 0x0800, ipv4(b"\xff" * 4, GUEST_IP, 1, icmp(8, 0, b"\0\7\0\7", b"bc"))))
    peer.none(lambda f: f.proto == 1 and f.l4[0] == 0 and f.l4[4:8] == b"\0\7\0\7", m)
    # An 10.0.2.255: ohne ARP an alle
    m = peer.mark()
    out(vm, "sende 10.0.2.255:4001 an alle", timeout=30)
    f = peer.wait(lambda f: f.proto == 17 and f.ip_dst == bytes([10, 0, 2, 255]), m, what="Datagramm an alle")
    if f.dst != BCAST or f.l4[8:] != b"an alle":
        raise Failed("Datagramm an 10.0.2.255 nicht an alle")
    # Ein Nachbar, der erst die zweite ARP-Anfrage beantwortet: das Datagramm wartet so lange
    peer.arp_extra[bytes([10, 0, 2, 77])] = [bytes.fromhex("02000000004d"), 1]
    m = peer.mark()
    out(vm, "sende 10.0.2.77:4000 spaet", timeout=30)
    f = peer.wait(lambda f: f.proto == 17 and f.ip_dst == bytes([10, 0, 2, 77]), m, timeout=5, what="spätes Datagramm")
    if f.dst != bytes.fromhex("02000000004d") or f.l4[8:] != b"spaet":
        raise Failed("das wartende Datagramm ging an die falsche MAC oder mit falschen Daten")
    if len([g for g in peer.frames[m:] if g.is_arp(op=1, tpa=bytes([10, 0, 2, 77]))]) < 2:
        raise Failed("keine zweite ARP-Anfrage")
    # Fuzzing: 600 kaputte und seltsame Rahmen
    # In Schüben zu 16 (so viele Empfangspuffer sind sicher frei): sonst verwirft schon das Gerät — wie
    # echtes Ethernet, aber dann sähe der Dienst die Rahmen gar nicht
    rnd = random.Random(19)
    frames = fuzz_frames(rnd, 600)
    for i, fr in enumerate(frames):
        peer.send(fr)
        if i % 16 == 15:
            time.sleep(0.02)
    time.sleep(1.0)
    m = peer.mark()
    peer.send(ping_frame(0x4321, 9, b"danach"))
    expect_echo_reply(peer, m, 0x4321, 9, b"danach")
    m = peer.mark()
    peer.send(udp_frame(5005, 7, b"lebt noch"))
    expect_udp(peer, m, 7, 5005, b"lebt noch")
    # Funde aus dem Test: eigenen Kanal unterschieben, verwaiste Ports
    t = out(vm, "run netzprobe +netz", timeout=60)
    if not re.search(r"netzprobe: \d+ Ports belegt und verwaist, alles abgewehrt", t) or "[netzprobe beendet, Exit-Code 0" not in t:
        raise Failed("netzprobe: %r" % t[-500:])
    # kill gibt den Port frei: ein neuer widerhall bekommt ihn gleich (nicht erst nach dem nächsten Datagramm)
    vm.line("kill 1")
    time.sleep(0.5)
    vm.line("jobs")
    vm.line("run widerhall +netz=7 &")
    vm.expect(r"widerhall: hört auf UDP-Port 7", 30)
    t = out(vm, "netz")
    mm = re.search(r"(\d+) Rahmen empfangen, (\d+) gesendet; 3 Port\(s\) offen", t)     # dhcp, dns, widerhall
    usable = len([fr for fr in frames if len(fr) >= 14])     # kürzere verwirft schon der Kernel
    if not mm or int(mm.group(1)) < usable:
        raise Failed("netz nach dem Fuzzing: %r" % t)
    vm.expect_not(NO_CRASH)
    vm.expect_not(r"netz\.vbc abgebrochen|widerhall\.vbc abgebrochen")


def run_one(entry, isos, verbose):
    name, cmdline, fn, opt = entry
    peer = EthPeer() if opt["net"] == "dgram" else None
    vm = Vm(isos[cmdline], uefi=opt["uefi"], disk=opt["disk"], net=("dgram", peer) if peer else opt["net"])
    vm.peer = peer
    t0 = time.time()
    try:
        fn(vm)
        ok, why = True, ""
    except Failed as e:
        ok, why = False, str(e)
    except Exception as e:     # Fehler im Test selbst
        ok, why = False, "%s: %s" % (type(e).__name__, e)
    dt = time.time() - t0
    out = vm.text()
    vm.close()
    if peer is not None:
        peer.close()
    return name, ok, why, dt, out


# ============================================================ Etappe 21: Programme nachladen

ANNAHME = "run annahme +katalog +schublade=programme +netz=21 &"


def liefer_modul():
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import liefern
    return liefern


def annahme_starten(vm):
    vm.line(ANNAHME)
    vm.expect(r"annahme: wartet auf UDP-Port 21", 30)


def roh(vm, paket, warte=1.0):
    """Ein Datagramm an die annahme schicken, alle Antworten (bis warte s Ruhe) zurückgeben. Immer vom
    selben Socket aus: die annahme nimmt Stücke nur vom Absender des Anfangs an."""
    s = getattr(vm, "roh_socket", None)
    if s is None:
        s = vm.roh_socket = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.settimeout(warte)
    s.sendto(paket, ("127.0.0.1", vm.liefer_port))
    antworten = []
    try:
        while True:
            antworten.append(s.recvfrom(2048)[0])
    except socket.timeout:
        pass
    return antworten


@test("liefern", "", net="user")
def t_liefern(vm):
    """Etappe 21: Programme übers Netz liefern — annehmen, prüfen, ablegen, starten; Ablehnungen; Protokoll."""
    L = liefer_modul()
    boot_to_shell(vm)
    if "open: Programm gruss gibt es nicht" not in out(vm, "run gruss"):
        raise Failed("gruss gibt es vor der Lieferung schon?")
    if "annahme: braucht Netz und Schublade" not in out(vm, "run annahme", timeout=30):
        raise Failed("annahme ohne Handles")
    # Ohne laufende annahme kommt nichts herein
    try:
        L.liefern(L.uebersetzen("beispiele/gruss.vl"), "gruss", port=vm.liefer_port, versuche=3)
        raise Failed("Lieferung ohne annahme wurde angenommen")
    except L.Fehler as e:
        if "keine Antwort" not in str(e):
            raise Failed("ohne annahme: %s" % e)
    annahme_starten(vm)
    gruss = L.uebersetzen("beispiele/gruss.vl")
    r = L.liefern(gruss, "gruss", port=vm.liefer_port)
    if "geprüft und abgelegt" not in r:
        raise Failed("Antwort auf die Lieferung: %r" % r)
    vm.expect(r"annahme: gruss \(%d Bytes\) geprüft und abgelegt \(run gruss\)" % len(gruss), 10)
    t = out(vm, "ls")
    if not re.search(r"geliefert \(in der Ablage unter programme/.*\n  gruss  \(%d Bytes\)" % len(gruss), t):
        raise Failed("ls zeigt gruss nicht: %r" % t[-300:])
    t = out(vm, "run gruss", timeout=30)
    if "gruss: Hallo aus der Ablage! Ich kam übers Netz und habe 2 Handles" not in t:
        raise Failed("run gruss: %r" % t)
    # Rechte kommen vom run-Befehl, nicht von der Herkunft
    if "habe 3 Handles" not in out(vm, "run gruss +katalog", timeout=30):
        raise Failed("run gruss +katalog: gruss hat nicht 3 Handles")
    # Abgelehnt: kaputter Bytecode (Verifier), eingebaute Namen, ungültige Namen, zu groß
    kaputt = gruss[:len(gruss) // 2]           # abgeschnitten: der Verifier sieht es sofort
    for daten, name, grund in ((kaputt, "kaputt", "Verifier: "),
                               (gruss, "shell", "eingebautes Programm"),
                               (gruss, "a b", "ungültiger Name"),
                               (gruss, "a/b", "ungültiger Name"),
                               (gruss, ".annahme", "ungültiger Name"),
                               (gruss, "x.vbc", "ungültiger Name"),
                               (b"VOID", "winzig", "Verifier: ")):
        try:
            r = L.liefern(daten, name, port=vm.liefer_port)
            raise Failed("%s wurde angenommen: %r" % (name, r))
        except L.Fehler as e:
            if grund not in str(e):
                raise Failed("%s abgelehnt mit %r (erwartet %r)" % (name, str(e), grund))
    if "kaputt" in out(vm, "ablage programme"):
        raise Failed("ein abgelehntes Programm liegt in der Ablage")
    # Protokoll: zu groß, Lücken und doppelte Stücke
    a = roh(vm, b"A" + struct.pack("<IIB", 77, 300 * 1024, 4) + b"gros")
    if not a or a[0][:1] != b"X" or "256 KiB" not in a[0][5:].decode():
        raise Failed("300 KiB: %r" % a)
    if roh(vm, b"A" + struct.pack("<IIB", 78, 10, 4) + b"luke") != [b"O" + struct.pack("<II", 78, 0)]:
        raise Failed("Anfang wurde nicht bestätigt")
    if roh(vm, b"S" + struct.pack("<II", 78, 5) + b"12345") != [b"O" + struct.pack("<II", 78, 0)]:
        raise Failed("ein Stück mit Lücke wurde angenommen")
    fremd = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)       # anderer Absender: wird nicht gehört
    fremd.sendto(b"S" + struct.pack("<II", 78, 0) + b"XXXXX", ("127.0.0.1", vm.liefer_port))
    fremd.close()
    # hätte der Fremde 5 Bytes untergebracht, stünde die Bestätigung jetzt bei 5, nicht bei 3
    if roh(vm, b"S" + struct.pack("<II", 78, 0) + b"123") != [b"O" + struct.pack("<II", 78, 3)]:
        raise Failed("erstes Stück (oder ein fremder Absender durfte mitschreiben)")
    if roh(vm, b"S" + struct.pack("<II", 78, 0) + b"123") != [b"O" + struct.pack("<II", 78, 3)]:
        raise Failed("doppeltes Stück verschob die Stelle")
    a = roh(vm, b"E" + struct.pack("<I", 78))
    if not a or a[0][:1] != b"X" or "unvollständig" not in a[0][5:].decode():
        raise Failed("Ende einer halben Lieferung: %r" % a)
    # eine neue Lieferung (anderer Absender) ersetzt diese: wer weiterschickt, erfährt es sofort
    fremd = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    fremd.sendto(b"A" + struct.pack("<IIB", 79, 10, 4) + b"neue", ("127.0.0.1", vm.liefer_port))
    fremd.settimeout(5)
    fremd.recvfrom(2048)
    fremd.close()
    a = roh(vm, b"S" + struct.pack("<II", 78, 3) + b"45")
    if not a or a[0][:1] != b"X" or "ersetzt" not in a[0][5:].decode():
        raise Failed("Stück einer ersetzten Lieferung: %r" % a)
    # ein großes Programm (die Shell selbst, unter anderem Namen)
    with open(os.path.join(BUILD, "programs", "shell.vbc"), "rb") as f:
        gross = f.read()
    if "geprüft und abgelegt" not in L.liefern(gross, "shell2", port=vm.liefer_port):
        raise Failed("die Shell als shell2")
    t = out(vm, "ablage programme")
    if ".annahme" in t:
        raise Failed("der Hilfsname der annahme blieb liegen: %r" % t)
    if not re.search(r"shell2 +Text, %d Bytes" % len(gross), t) or not re.search(r"gruss +Text, %d Bytes" % len(gruss), t):
        raise Failed("ablage programme: %r" % t)
    # zu wenig Speicher in der Bank des Jobs: der lader sagt es, nichts bleibt hängen
    t = out(vm, "run shell2 +speicher=64", timeout=60)
    if "shell2 (geliefert): " not in t:
        raise Failed("shell2 mit 64 KiB: %r" % t)
    # Geprüft wird bei JEDEM Start: wer die Bytes in der Ablage ersetzt, bekommt kein Programm
    vm.line("leg programme/gruss das ist kein Programm")
    t = out(vm, "run gruss", timeout=30)
    if "gruss (geliefert): gruss: keine void-Datei" not in t:
        raise Failed("überschriebenes gruss: %r" % t)
    # neu liefern ersetzt; weg entfernt
    if "geprüft und abgelegt" not in L.liefern(gruss, "gruss", port=vm.liefer_port):
        raise Failed("gruss ein zweites Mal")
    if "Hallo aus der Ablage" not in out(vm, "run gruss", timeout=30):
        raise Failed("gruss nach dem Ersetzen")
    vm.line("weg programme/gruss")
    if "open: Programm gruss gibt es nicht" not in out(vm, "run gruss"):
        raise Failed("gruss nach weg")
    t = out(vm, "jobs")
    if "annahme" not in t:
        raise Failed("annahme läuft nicht mehr: %r" % t)
    vm.expect_not(NO_CRASH)


@test("liefern-welt", "", net="user")
def t_liefern_welt(vm):
    """Etappe 21: gelieferte Programme überstehen sichern + Neustart — in der Ablage und mitten im Lauf."""
    L = liefer_modul()
    boot_to_shell(vm)
    annahme_starten(vm)
    for name in ("gruss", "wecker"):
        if "geprüft und abgelegt" not in L.liefern(L.uebersetzen("beispiele/%s.vl" % name), name,
                                                    port=vm.liefer_port):
            raise Failed("Lieferung %s" % name)
    seit = len(vm.text())
    vm.line("run wecker &")
    warte_im_text(vm, r"wecker: ich schlafe 20 Sekunden", seit)
    if not re.search(r"gesichert: Sicherung Nr\. 1\n", vm.line("sichern")):
        raise Failed("sichern")
    vm2 = reboot(vm)
    try:
        vm2.expect(r"Welt aus Sicherung Nr\. 1 wiederhergestellt", 120)
        vm2.expect(r"wiederhergestellt aus Sicherung Nr\. 1 — alles läuft weiter, wo es war\n", 30)
        vm2.expect(r"void> ", 30)
        t = out(vm2, "jobs")
        if "wecker" not in t or "annahme" not in t:
            raise Failed("jobs nach dem Neustart: %r" % t)
        if "Hallo aus der Ablage" not in out(vm2, "run gruss", timeout=30):
            raise Failed("gruss nach dem Neustart")
        # der wecker lief beim Sichern: seine Bytes kamen mit der Sicherung, er schläft zu Ende
        vm2.expect(r"wecker: ausgeschlafen", 40)
        if "[wecker beendet, Exit-Code 7" not in out(vm2, "jobs"):
            raise Failed("das Ende des geladenen weckers wird nicht gemeldet")
        # und die annahme nimmt nach dem Neustart weiter an (ihr Port lebt im Netz-Dienst weiter)
        if "geprüft und abgelegt" not in L.liefern(L.uebersetzen("beispiele/gruss.vl"), "gruss2",
                                                    port=vm2.liefer_port):
            raise Failed("Lieferung nach dem Neustart")
        if "Hallo aus der Ablage" not in out(vm2, "run gruss2", timeout=30):
            raise Failed("gruss2")
        vm2.expect_not(NO_CRASH)
    finally:
        vm2.stop()


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("names", nargs="*")
    ap.add_argument("-l", "--list", action="store_true")
    ap.add_argument("-v", "--verbose", action="store_true")
    ap.add_argument("-j", "--jobs", type=int, default=max(1, min(8, (os.cpu_count() or 2) // 2)))
    args = ap.parse_args()

    if args.list:
        for name, cmdline, fn, opt in TESTS:
            print("  %-22s %-18s %s" % (name, cmdline or "-", opt["doc"]))
        return 0

    chosen = [t for t in TESTS if not args.names or any(t[0].startswith(n) for n in args.names)]
    if not chosen:
        print("keine passenden Tests (-l zeigt alle)")
        return 2
    skipped = [t for t in chosen if t[3]["needs"] and not os.path.exists(t[3]["needs"])]
    chosen = [t for t in chosen if t not in skipped]

    os.makedirs(os.path.join(BUILD, "test"), exist_ok=True)
    isos = {}
    for c in sorted({t[1] for t in chosen}):
        key = re.sub(r"[^a-zA-Z0-9]+", "_", c) or "default"
        path = os.path.join(BUILD, "test", key + ".iso")
        build_iso(c, path)
        isos[c] = path

    print("%d Tests, %d parallel" % (len(chosen), args.jobs))
    failed = []
    t0 = time.time()
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as ex:
        futs = [ex.submit(run_one, t, isos, args.verbose) for t in chosen]
        for f in concurrent.futures.as_completed(futs):
            name, ok, why, dt, out = f.result()
            print("  %s %-22s %5.1f s  %s" % ("ok  " if ok else "FEHL", name, dt, why))
            if args.verbose or not ok:
                tail = out if args.verbose else out[-3000:]
                print("    --- Konsole%s ---" % ("" if args.verbose else " (Ende)"))
                print("\n".join("    | " + l for l in tail.splitlines()))
            if not ok:
                failed.append(name)
    for t in skipped:
        print("  --   %-22s übersprungen (%s fehlt)" % (t[0], t[3]["needs"]))
    print("%d von %d bestanden in %.0f s%s" % (len(chosen) - len(failed), len(chosen), time.time() - t0,
                                               "" if not failed else " — fehlgeschlagen: " + ", ".join(failed)))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
