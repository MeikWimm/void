# void — build system
#
#   make            Kernel + bootfähiges ISO bauen (build/void.iso)
#   make run        In QEMU starten (BIOS), serielle Ausgabe im Terminal
#   make run-uefi   In QEMU mit UEFI-Firmware (OVMF) starten
#   make run-headless  Ohne Fenster, nur serielle Ausgabe (gut für Tests)
#   make debug      QEMU wartet auf GDB (gdb build/void.elf -ex 'target remote :1234')
#   make clean      Build-Ordner löschen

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
CFLAGS := -std=gnu11 -O2 -g -pipe -Wall -Wextra \
	-ffreestanding -fno-stack-protector -fno-stack-check \
	-fno-PIC -fno-pie -fno-lto -fno-omit-frame-pointer \
	-ffunction-sections -fdata-sections \
	-m64 -march=x86-64 -mabi=sysv \
	-mno-80387 -mno-mmx -mno-sse -mno-sse2 \
	-mno-red-zone -mcmodel=kernel
CPPFLAGS := -I kernel/include -MMD -MP
LDFLAGS  := -m elf_x86_64 -nostdlib -static -z max-page-size=0x1000 \
	-z noexecstack --gc-sections -T kernel/linker.ld

SRCS := $(shell find kernel/src -name '*.c')
OBJS := $(SRCS:kernel/src/%.c=$(BUILD)/obj/%.o)

QEMU_FLAGS := -M q35 -m 256M -cdrom $(ISO) -boot d -serial stdio -no-reboot -no-shutdown

.PHONY: all run run-uefi run-headless debug clean distclean

all: $(ISO)

# --- Kernel -----------------------------------------------------------------

$(BUILD)/obj/%.o: kernel/src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

$(KERNEL): $(OBJS) kernel/linker.ld
	$(LD) $(LDFLAGS) $(OBJS) -o $@

-include $(OBJS:.o=.d)

# --- Limine (Bootloader-Binaries, nicht im Repo) ----------------------------

limine/limine:
	rm -rf limine
	git clone --branch=$(LIMINE_BRANCH) --depth=1 $(LIMINE_URL) limine
	$(MAKE) -C limine CC=$(CC)

# --- ISO --------------------------------------------------------------------

$(ISO): $(KERNEL) limine.conf limine/limine
	rm -rf $(BUILD)/iso_root
	mkdir -p $(BUILD)/iso_root/boot/limine $(BUILD)/iso_root/EFI/BOOT
	cp $(KERNEL) $(BUILD)/iso_root/boot/void.elf
	cp limine.conf limine/limine-bios.sys limine/limine-bios-cd.bin \
	   limine/limine-uefi-cd.bin $(BUILD)/iso_root/boot/limine/
	cp limine/BOOTX64.EFI $(BUILD)/iso_root/EFI/BOOT/
	xorriso -as mkisofs -R -r -J -b boot/limine/limine-bios-cd.bin \
		-no-emul-boot -boot-load-size 4 -boot-info-table -hfsplus \
		-apm-block-size 2048 --efi-boot boot/limine/limine-uefi-cd.bin \
		-efi-boot-part --efi-boot-image --protective-msdos-label \
		$(BUILD)/iso_root -o $@ 2>/dev/null
	./limine/limine bios-install $@

# --- Starten ----------------------------------------------------------------

run: $(ISO)
	$(QEMU) $(QEMU_FLAGS)

run-uefi: $(ISO)
	$(QEMU) $(QEMU_FLAGS) -drive if=pflash,unit=0,format=raw,file=$(OVMF),readonly=on

run-headless: $(ISO)
	$(QEMU) $(QEMU_FLAGS) -display none

debug: $(ISO)
	$(QEMU) $(QEMU_FLAGS) -s -S

clean:
	rm -rf $(BUILD)

distclean: clean
	rm -rf limine
