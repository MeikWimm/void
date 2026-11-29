#pragma once
#include <stdbool.h>
#include <stdint.h>

/*
 * PCI: wie der Kernel Geräte findet, die nicht "schon immer da" sind.
 *
 * Jedes PCI-Gerät hat einen Konfigurationsraum (256 Bytes) mit festem Aufbau:
 *
 *   0x00  Hersteller (vendor) und Gerät (device) — 0xFFFF = hier steckt nichts
 *   0x04  Befehlsregister: Speicherzugriff an, Busmaster (darf selbst RAM lesen/schreiben = DMA)
 *   0x08  Klasse (z. B. 01 = Massenspeicher, 02 = Netzwerk, 06 = Brücke)
 *   0x0E  Header-Typ (Bit 7: Gerät hat mehrere Funktionen)
 *   0x10  BAR 0–5: wo die Register des Geräts im Adressraum liegen (die Firmware hat sie verteilt)
 *   0x34  Anfang der Capability-Liste: zusätzliche Fähigkeiten, verkettet (MSI-X, virtio, ...)
 *
 * Erreichbar über zwei I/O-Ports (0xCF8 Adresse, 0xCFC Daten) — "Mechanismus 1", den jeder
 * PC-kompatible Chipsatz kann. Adressiert wird mit Bus (0–255), Gerät (0–31), Funktion (0–7).
 */

#define PCI_MAX_DEVICES 32

struct pci_bar {
    uint64_t base;      // physische Adresse (Speicher) oder Port (I/O)
    uint64_t size;
    bool     io;        // I/O-Ports statt Speicher
    bool     is64;      // belegt auch den nächsten BAR (obere 32 Bit)
};

struct pci_device {
    uint8_t  bus, dev, fn;
    uint16_t vendor, device;
    uint8_t  class_code, subclass, prog_if;
    uint8_t  irq_pin;
    struct pci_bar bar[6];
    const char *driver;     // wer sich darum kümmert (NULL: niemand)
};

void     pci_init(void);                 // alle Busse absuchen
uint32_t pci_count(void);
struct pci_device *pci_get(uint32_t i);
const char *pci_class_name(const struct pci_device *d);

uint32_t pci_read32(const struct pci_device *d, uint8_t off);
uint16_t pci_read16(const struct pci_device *d, uint8_t off);
uint8_t  pci_read8(const struct pci_device *d, uint8_t off);
void     pci_write32(const struct pci_device *d, uint8_t off, uint32_t v);
void     pci_write16(const struct pci_device *d, uint8_t off, uint16_t v);

/* Capability-Liste: Offset der nächsten Capability mit dieser ID nach `after` (0 = von vorn), 0 = keine. */
uint8_t  pci_find_cap(const struct pci_device *d, uint8_t id, uint8_t after);
#define PCI_CAP_MSIX   0x11
#define PCI_CAP_VENDOR 0x09     // herstellerspezifisch (virtio beschreibt damit seine Register)

void     pci_enable(const struct pci_device *d);     // Speicherzugriff + Busmaster an, INTx aus

/*
 * MSI-X: ein Interrupt ohne Leitung. Statt einen Pin zu ziehen, SCHREIBT das Gerät einen
 * Wert an eine Adresse — 0xFEE00000 ist der Local APIC. Die Adresse wählt die CPU, der Wert
 * den Vektor. Kein I/O APIC, keine Verdrahtungstabelle (die stünde in ACPI-Bytecode, AML).
 * Eintrag `entry` der Tabelle auf `vector` dieser CPU richten und MSI-X einschalten.
 */
bool     pci_msix_setup(const struct pci_device *d, uint16_t entry, uint8_t vector);
