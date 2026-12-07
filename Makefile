# void — build system
#
#   make            Kernel + bootfähiges ISO bauen (build/void.iso)
#   make run        In QEMU starten (BIOS), serielle Ausgabe im Terminal
#   make run-uefi   In QEMU mit UEFI-Firmware (OVMF) starten
#   make run-headless  Ohne Fenster, nur serielle Ausgabe (gut für Tests)
#   make debug      QEMU wartet auf GDB (gdb build/void.elf -ex 'target remote :1234')
#   make trace      Boot aufzeichnen und als build/trace.html anzeigen (Viewer)
#                   Optionen: TEST=uaf (Selbsttest), UEFI=1, MEM=1G
#   make test       Automatische Boot-Tests in QEMU (tools/test.py), ONLY="shell nmi" für eine Auswahl
#   make disk-reset Platte (build/disk.img) leeren
#   make clean      Build-Ordner löschen (samt Platte)

BUILD   := build
KERNEL  := $(BUILD)/void.elf
ISO     := $(BUILD)/void.iso

CC      := gcc
LD      := ld
QEMU    := qemu-system-x86_64

LIMINE_BRANCH := v11.x-binary
LIMINE_URL    := https://github.com/limine-bootloader/limine.git
OVMF          := /usr/share/edk2/ovmf/OVMF_CODE.fd

# Freestanding: keine libc, kein Laufzeitsystem, nichts vom Host.
# Zeile 3+4: brauchbare Stack-Traces — Funktionen legen ihren Frame möglichst
# früh an, und Aufrufe werden nie zu Sprüngen. Ganz exakt ist das nicht
# (Blattfunktionen bekommen bei GCC keinen Frame, und der Compiler darf Befehle
# vor "mov rbp, rsp" ziehen) — diese Fälle fängt panic.c mit einem "?"-Eintrag ab.
# -fno-delete-null-pointer-checks: Adresse 0 ist für den Kernel nicht "unmöglich";
# GCC darf Zugriffe darauf nicht wegoptimieren (macht Linux genauso).
CFLAGS := -std=gnu11 -O2 -g -pipe -Wall -Wextra \
	-ffreestanding -fno-stack-protector -fno-stack-check \
	-fno-omit-frame-pointer \
	-fno-optimize-sibling-calls -fno-shrink-wrap \
	-fno-delete-null-pointer-checks \
	-fno-PIC -fno-pie -fno-lto \
	-ffunction-sections -fdata-sections \
	-m64 -march=x86-64 -mabi=sysv \
	-mno-80387 -mno-mmx -mno-sse -mno-sse2 \
	-mno-red-zone -mcmodel=kernel
CPPFLAGS := -I kernel/include -MMD -MP
LDFLAGS  := -m elf_x86_64 -nostdlib -static -z max-page-size=0x1000 \
	-z noexecstack --gc-sections --orphan-handling=error -T kernel/linker.ld

CSRCS := $(shell find kernel/src -name '*.c')
ASRCS := $(shell find kernel/src -name '*.S')
OBJS  := $(CSRCS:kernel/src/%.c=$(BUILD)/obj/%.o) $(ASRCS:kernel/src/%.S=$(BUILD)/obj/%.S.o)

# void-Programme (Bytecode): programs/*.vasm -> build/programs/*.vbc -> build/programs.tar
# und VL-Programme: programs/*.vl -> (vlc.py) -> Bytecode; programs/lib/ wird nur importiert
VASM_SRCS := $(shell find programs -name '*.vasm')
VL_SRCS   := $(shell find programs -name '*.vl' -not -path 'programs/lib/*')
VBC       := $(VASM_SRCS:programs/%.vasm=$(BUILD)/programs/%.vbc) $(VL_SRCS:programs/%.vl=$(BUILD)/programs/%.vbc)
PROGRAMS  := $(BUILD)/programs.tar

# Etappe 14: eine Platte (virtio-blk) — build/disk.img, 64 MiB (seit Etappe 17; vorher 8), bleibt zwischen zwei Starts erhalten
# (make clean löscht sie). disable-legacy=on: nur die moderne virtio-1.x-Schnittstelle.
DISK       := $(BUILD)/disk.img
DISK_FLAGS := -drive file=$(DISK),if=none,format=raw,id=platte -device virtio-blk-pci,drive=platte,disable-legacy=on
# Etappe 19: eine Netzkarte (virtio-net) am "user"-Netz von QEMU: der Gast ist 10.0.2.15, QEMU selbst
# spielt das Gateway 10.0.2.2 (beantwortet ARP und ping, leitet weiter). hostfwd: UDP an Port 5555 des
# Rechners landet auf Port 7 im Gast (run widerhall +netz=7 &, dann: echo hallo | nc -u -w1 localhost 5555).
# Etappe 21: UDP an 5556 landet auf Port 21 — dort nimmt die annahme Programme an (tools/liefern.py).
# Etappe 22: die Adresse 10.0.2.15 vergibt QEMUs DHCP-Server; DNS-Server ist 10.0.2.3 (fragt beim Rechner nach).
NET_FLAGS  := -netdev user,id=netz,hostfwd=udp:127.0.0.1:5555-:7,hostfwd=udp:127.0.0.1:5556-:21 -device virtio-net-pci,netdev=netz,disable-legacy=on
QEMU_FLAGS := -M q35 -m 256M -cdrom $(ISO) -boot d -serial stdio -no-reboot -no-shutdown $(DISK_FLAGS) $(NET_FLAGS)

.PHONY: all run run-uefi run-headless debug trace check-vl test clean distclean disk-reset

all: $(ISO)

# --- Kernel -----------------------------------------------------------------

# Alle Objekte hängen auch vom Makefile ab: ändern sich CFLAGS, wird alles neu gebaut.
$(BUILD)/obj/%.o: kernel/src/%.c Makefile
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

# .S = Assembler mit C-Präprozessor; gcc ruft dafür intern `as` auf
$(BUILD)/obj/%.S.o: kernel/src/%.S Makefile
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) -m64 -g -c $< -o $@

$(KERNEL): $(OBJS) kernel/linker.ld
	$(LD) $(LDFLAGS) $(OBJS) -o $@

-include $(OBJS:.o=.d)

# --- Programme ----------------------------------------------------------------

$(BUILD)/programs/%.vbc: programs/%.vasm tools/vasm.py
	@mkdir -p $(dir $@)
	python3 tools/vasm.py $< -o $@

$(BUILD)/programs/%.vbc: programs/%.vl tools/vlc.py tools/vasm.py $(wildcard programs/lib/*.vl)
	@mkdir -p $(dir $@)
	python3 tools/vlc.py $< -o $@

# ustar: das einfachste Tar-Format — das liest kernel/src/initrd.c
# Nur die Programme mit Quelltext kommen ins Archiv (nicht übrig gebliebene .vbc gelöschter Quellen);
# programs.list ändert sich, wenn Quellen dazukommen oder wegfallen, und baut das Archiv dann neu.
PROG_NAMES := $(sort $(VBC:$(BUILD)/programs/%=%))
$(BUILD)/programs.list: FORCE
	@mkdir -p $(BUILD)
	@echo '$(PROG_NAMES)' | cmp -s - $@ || echo '$(PROG_NAMES)' > $@

$(PROGRAMS): $(VBC) $(BUILD)/programs.list
	tar --format=ustar --owner=0 --group=0 -cf $@ -C $(BUILD)/programs $(PROG_NAMES)

.PHONY: FORCE
FORCE:

# --- Limine (Bootloader-Binaries, nicht im Repo) ----------------------------

limine/limine:
	rm -rf limine
	git clone --branch=$(LIMINE_BRANCH) --depth=1 $(LIMINE_URL) limine
	$(MAKE) -C limine CC=$(CC)

# --- ISO --------------------------------------------------------------------

# build_iso(limine.conf, ziel.iso): bootfähiges ISO für BIOS und UEFI bauen
define build_iso
	rm -rf $(2).root
	mkdir -p $(2).root/boot/limine $(2).root/EFI/BOOT
	cp $(KERNEL) $(2).root/boot/void.elf
	cp $(PROGRAMS) $(2).root/boot/programs.tar
	cp $(1) $(2).root/boot/limine/limine.conf
	cp limine/limine-bios.sys limine/limine-bios-cd.bin \
	   limine/limine-uefi-cd.bin $(2).root/boot/limine/
	cp limine/BOOTX64.EFI $(2).root/EFI/BOOT/
	xorriso -as mkisofs -R -r -J -b boot/limine/limine-bios-cd.bin \
		-no-emul-boot -boot-load-size 4 -boot-info-table -hfsplus \
		-apm-block-size 2048 --efi-boot boot/limine/limine-uefi-cd.bin \
		-efi-boot-part --efi-boot-image --protective-msdos-label \
		$(2).root -o $(2) 2>/dev/null
	./limine/limine bios-install $(2) >/dev/null
	rm -rf $(2).root
endef

$(ISO): $(KERNEL) $(PROGRAMS) limine.conf limine/limine
	$(call build_iso,limine.conf,$@)

# --- Platte -------------------------------------------------------------------

# Nur anlegen, wenn es sie noch nicht gibt — ihr Inhalt soll Neustarts überleben
$(DISK):
	@mkdir -p $(BUILD)
	truncate -s 64M $@

disk-reset:
	rm -f $(DISK)
	truncate -s 64M $(DISK)

# --- Starten ----------------------------------------------------------------

run: $(ISO) $(DISK)
	@sh tools/plattenhinweis.sh $(DISK)
	$(QEMU) $(QEMU_FLAGS)

run-uefi: $(ISO) $(DISK)
	@sh tools/plattenhinweis.sh $(DISK)
	$(QEMU) $(QEMU_FLAGS) -drive if=pflash,unit=0,format=raw,file=$(OVMF),readonly=on

run-headless: $(ISO) $(DISK)
	@sh tools/plattenhinweis.sh $(DISK)
	$(QEMU) $(QEMU_FLAGS) -display none

debug: $(ISO) $(DISK)
	$(QEMU) $(QEMU_FLAGS) -s -S

# --- Trace-Viewer -----------------------------------------------------------
# Eigenes ISO ohne Menü (timeout 0), optional mit test=$(TEST); tools/trace.py
# startet es, fängt den Trace von COM2 auf und baut daraus eine HTML-Seite.

trace: $(KERNEL) $(PROGRAMS) limine/limine
	printf 'timeout: 0\n\n/void\n    protocol: limine\n    path: boot():/boot/void.elf\n    module_path: boot():/boot/programs.tar\n    cmdline: %s\n' \
		"$(if $(TEST),test=$(TEST))" > $(BUILD)/trace.conf
	$(call build_iso,$(BUILD)/trace.conf,$(BUILD)/trace.iso)
	python3 tools/trace.py --iso $(BUILD)/trace.iso --elf $(KERNEL) --out $(BUILD)/trace.html \
		--mem $(or $(MEM),256M) $(if $(UEFI),--uefi --ovmf $(OVMF))

# Der VL-Compiler muss diese Programme ablehnen — mit der Meldung aus ihrer ersten Zeile
check-vl:
	python3 tools/vl_tests/run.py

# Boot-Tests: jeder Test startet void in QEMU (ohne Fenster), tippt Befehle und prüft
# serielle Ausgabe, Bildschirm (screendump) und Trace. Baut je Kommandozeile ein eigenes ISO.
test: $(KERNEL) $(PROGRAMS) limine/limine check-vl
	python3 tools/test.py $(ONLY)

clean:
	rm -rf $(BUILD)

distclean: clean
	rm -rf limine
