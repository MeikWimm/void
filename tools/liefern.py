#!/usr/bin/env python3
"""liefern — ein Programm vom Rechner nach void schicken (Etappe 21).

    void> run annahme +katalog +schublade=programme +netz=21 &
    $ python3 tools/liefern.py beispiele/gruss.vl          # .vl wird erst übersetzt
    $ python3 tools/liefern.py build/x.vbc --name x         # oder fertiger Bytecode
    void> run gruss

Bei `make run` leitet QEMU UDP an 127.0.0.1:5556 auf Port 21 im Gast weiter (Makefile, NET_FLAGS).
Das Protokoll steht in programs/annahme.vl: Anfang, Stücke (je bis 224 Bytes, jedes wird bestätigt,
Unbestätigtes wird wiederholt), Ende. Auf das Ende antwortet void erst, wenn der Verifier das
Programm geprüft und die Ablage es aufbewahrt hat — oder mit dem Grund, warum nicht.
"""
import argparse
import os
import random
import socket
import struct
import subprocess
import sys
import tempfile
import time

STUECK = 224
GROESSE_MAX = 256 * 1024


class Fehler(Exception):
    pass


def uebersetzen(quelle):
    """VL -> Bytecode mit tools/vlc.py (Bibliotheken kommen aus programs/lib)."""
    vlc = os.path.join(os.path.dirname(os.path.abspath(__file__)), "vlc.py")
    with tempfile.TemporaryDirectory() as d:
        ziel = os.path.join(d, "p.vbc")
        r = subprocess.run([sys.executable, vlc, quelle, "-o", ziel], capture_output=True, text=True)
        if r.returncode != 0:
            raise Fehler("Übersetzen ging nicht:\n" + r.stdout + r.stderr)
        with open(ziel, "rb") as f:
            return f.read()


class Lieferung:
    def __init__(self, host, port, zeit=0.3, versuche=30, log=None):
        self.ziel = (host, port)
        self.zeit = zeit
        self.versuche = versuche
        self.log = log or (lambda s: None)
        self.s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.kennung = random.getrandbits(32)

    def close(self):
        self.s.close()

    def _frage(self, paket, passt, zeit=None):
        """paket schicken, bis eine passende Antwort kommt (passt(antwort) -> Ergebnis oder None)."""
        zeit = zeit or self.zeit
        for _ in range(self.versuche):
            self.s.sendto(paket, self.ziel)
            ende = time.monotonic() + zeit
            while True:
                rest = ende - time.monotonic()
                if rest <= 0:
                    break
                self.s.settimeout(rest)
                try:
                    antwort, _ = self.s.recvfrom(2048)
                except socket.timeout:
                    break
                except ConnectionRefusedError:
                    break       # (lokal: noch niemand da) — gleich noch einmal
                if len(antwort) < 5 or struct.unpack_from("<I", antwort, 1)[0] != self.kennung:
                    continue    # alte Antwort einer früheren Lieferung
                if antwort[0:1] == b"X":
                    raise Fehler(antwort[5:].decode("utf-8", "replace"))
                r = passt(antwort)
                if r is not None:
                    return r
        raise Fehler("keine Antwort von void (läuft die annahme? run annahme +katalog +schublade=programme +netz=21 &)")

    def _bestaetigt(self, stelle):
        def passt(a):
            if a[0:1] == b"O" and len(a) >= 9 and struct.unpack_from("<I", a, 5)[0] >= stelle:
                return True
            return None
        return passt

    def schicken(self, name, daten):
        nb = name.encode()
        k = self.kennung
        self._frage(b"A" + struct.pack("<IIB", k, len(daten), len(nb)) + nb, self._bestaetigt(0))
        self.log("Anfang bestätigt: %s, %d Bytes" % (name, len(daten)))
        for stelle in range(0, len(daten), STUECK):
            teil = daten[stelle:stelle + STUECK]
            self._frage(b"S" + struct.pack("<II", k, stelle) + teil, self._bestaetigt(stelle + len(teil)))
        self.log("alle Stücke bestätigt")
        # Prüfen und Ablegen dauert: länger auf die Antwort warten (die annahme beantwortet wiederholte
        # 'E' mit demselben Ergebnis)
        return self._frage(b"E" + struct.pack("<I", k),
                           lambda a: a[5:].decode("utf-8", "replace") if a[0:1] == b"F" else None, zeit=2.0)


def liefern(daten, name, host="127.0.0.1", port=5556, log=None, **kw):
    """Für Tests: liefert und gibt die Antwort von void zurück (Fehler -> Fehler)."""
    if len(daten) > GROESSE_MAX:
        raise Fehler("%d Bytes — höchstens %d" % (len(daten), GROESSE_MAX))
    l = Lieferung(host, port, log=log, **kw)
    try:
        return l.schicken(name, daten)
    finally:
        l.close()


def main():
    ap = argparse.ArgumentParser(description="Programm nach void liefern (Etappe 21)")
    ap.add_argument("datei", help=".vl (wird übersetzt) oder .vbc")
    ap.add_argument("--name", help="Name in void (Standard: Dateiname ohne Endung)")
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=5556, help="UDP-Port auf dem Rechner (Standard 5556 -> 21 im Gast)")
    ap.add_argument("-v", action="store_true", help="Fortschritt zeigen")
    a = ap.parse_args()
    name = a.name or os.path.splitext(os.path.basename(a.datei))[0]
    try:
        if a.datei.endswith(".vl"):
            daten = uebersetzen(a.datei)
        else:
            with open(a.datei, "rb") as f:
                daten = f.read()
        t0 = time.monotonic()
        antwort = liefern(daten, name, a.host, a.port, log=(lambda s: print("  " + s)) if a.v else None)
        print("%s: %d Bytes in %.1f s — %s" % (name, len(daten), time.monotonic() - t0, antwort))
    except (Fehler, OSError) as e:
        print("liefern: %s" % e, file=sys.stderr)
        sys.exit(1)


if __name__ == "__main__":
    main()
