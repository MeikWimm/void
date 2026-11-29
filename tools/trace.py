#!/usr/bin/env python3
"""Boot-Trace von void aufzeichnen und als HTML-Seite ausgeben.

Startet void in QEMU, hängt eine Datei an COM2 (dort schreibt explain.c den
Trace als JSON hin) und eine an COM1 (die Konsolen-Ausgabe), wartet auf die
Endmarkierung, löst Kerneladressen mit addr2line in Funktionsnamen auf und
setzt alles in tools/trace-viewer.html ein. Ergebnis: eine einzelne HTML-Datei
ohne externe Abhängigkeiten.

Normalerweise über `make trace` aufgerufen (TEST=..., UEFI=1, MEM=...).
"""
import argparse
import json
import os
import re
import subprocess
import sys
import tempfile
import time

BEGIN = "@@VOID-TRACE-BEGIN@@"
END = "@@VOID-TRACE-END@@"
ANSI = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")
KADDR = re.compile(r"0xffffffff8[0-9a-f]{7}")


def run_qemu(args, workdir):
    com1 = os.path.join(workdir, "com1.log")
    com2 = os.path.join(workdir, "com2.log")
    cmd = ["qemu-system-x86_64", "-M", "q35", "-m", args.mem, "-cdrom", args.iso, "-boot", "d",
           "-display", "none", "-no-reboot", "-no-shutdown",
           "-serial", "file:" + com1, "-serial", "file:" + com2]
    if args.uefi:
        cmd += ["-drive", "if=pflash,unit=0,format=raw,file=%s,readonly=on" % args.ovmf]
    # Etappe 14: eine frische Platte (virtio-blk) für diesen Lauf
    disk = os.path.join(workdir, "disk.img")
    with open(disk, "wb") as f:
        f.truncate(8 << 20)
    cmd += ["-drive", "file=%s,if=none,format=raw,id=platte" % disk,
            "-device", "virtio-blk-pci,drive=platte,disable-legacy=on"]
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    deadline = time.time() + args.timeout
    text = ""
    try:
        while time.time() < deadline:
            time.sleep(0.25)
            if os.path.exists(com2):
                with open(com2, encoding="utf-8", errors="replace") as f:
                    text = f.read()
                if END in text:
                    break
            if proc.poll() is not None:     # QEMU hat sich beendet (z. B. Triple Fault ohne -no-shutdown)
                break
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
    console = ""
    if os.path.exists(com1):
        with open(com1, encoding="utf-8", errors="replace") as f:
            console = ANSI.sub("", f.read()).replace("\r", "")
    return text, console


def symbolize(elf, addresses):
    """Kerneladressen -> "funktion (datei:zeile)" über addr2line."""
    if not addresses:
        return {}
    addrs = sorted(addresses)
    try:
        out = subprocess.run(["addr2line", "-f", "-e", elf] + addrs, capture_output=True,
                             text=True, check=True).stdout.splitlines()
    except (OSError, subprocess.CalledProcessError):
        return {}
    root = os.path.abspath(os.path.join(os.path.dirname(elf), ".."))    # build/void.elf -> Projektordner
    result = {}
    for i, a in enumerate(addrs):
        func, loc = out[2 * i], out[2 * i + 1]
        if func == "??" or loc.startswith("??"):
            continue    # keine Quelltextzeile: Datenadresse (addr2line nennt sonst das nächste Symbol)
        loc = os.path.relpath(loc, root) if loc.startswith("/") else loc
        result[a] = "%s (%s)" % (func, loc.split(" ")[0])
    return result


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--iso", required=True)
    ap.add_argument("--elf", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--template", default=os.path.join(os.path.dirname(__file__), "trace-viewer.html"))
    ap.add_argument("--mem", default="256M")
    ap.add_argument("--uefi", action="store_true")
    ap.add_argument("--ovmf", default="/usr/share/edk2/ovmf/OVMF_CODE.fd")
    ap.add_argument("--timeout", type=float, default=90)
    args = ap.parse_args()

    with tempfile.TemporaryDirectory(prefix="void-trace-") as tmp:
        raw, console = run_qemu(args, tmp)

    if BEGIN not in raw or END not in raw:
        sys.stderr.write("trace.py: kein vollständiger Trace auf COM2 angekommen.\n")
        if console:
            sys.stderr.write("--- Konsole (Ende) ---\n" + console[-2000:] + "\n")
        return 1
    data = json.loads(raw.split(BEGIN, 1)[1].split(END, 1)[0])

    found = set()
    for e in data["events"]:
        found.update(KADDR.findall(e["text"]))
    data["symbols"] = symbolize(args.elf, found)
    data["console"] = console
    data["recorded"] = {"mem": args.mem, "uefi": args.uefi, "iso": os.path.basename(args.iso)}

    with open(args.template, encoding="utf-8") as f:
        page = f.read()
    # "</" escapen, damit ein String im JSON nie ein </script> bilden kann
    blob = json.dumps(data, ensure_ascii=False).replace("</", "<\\/")
    marker = "const TRACE = /*__VOID_TRACE__*/null;"
    if marker not in page:
        sys.stderr.write("trace.py: Markierung in %s nicht gefunden\n" % args.template)
        return 1
    page = page.replace(marker, "const TRACE = " + blob + ";", 1)
    with open(args.out, "w", encoding="utf-8") as f:
        f.write(page)
    print("Trace: %d Ereignisse, %d Phasen%s -> %s" % (
        len(data["events"]), len(data["phases"]), ", ABSTURZ" if data["crashed"] else "", args.out))
    print("Öffnen mit:  xdg-open %s" % args.out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
