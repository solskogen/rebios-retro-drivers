# drivers/chipset/rules.mk - Chipset / ACPI / Ports INFs + Win98 PCI IRQ Miniport

TARGETS  += $(DIST)/x2lirq98.pci
INF_SRCS += drivers/chipset/rebios_chipset.inf
INF_SRCS += drivers/chipset/rebios_acpi.inf
INF_SRCS += drivers/chipset/rebios_ports.inf

INF_SRCS2K += drivers/chipset/rebios_chipset2k.inf
INF_SRCS2K += drivers/chipset/rebios_acpi2k.inf

INF_SRCSXP64 += drivers/chipset/rebios_chipset2k.inf
INF_SRCSXP64 += drivers/chipset/rebios_acpi2k.inf

$(BUILD)/x2lirq98.o: drivers/chipset/x2lirq98.c | dirs
	$(CC) $(CFLAGS_DRV) -c $< -o $@

$(DIST)/x2lirq98.pci: $(BUILD)/x2lirq98.o drivers/chipset/x2lirq98.def tools/pe_fixup.py | dirs
	$(CC) -nostdlib -shared -Wl,--subsystem,native:4.0 -Wl,--entry,_DriverEntry@8 \
		-Wl,--image-base,0x10000 -Wl,--file-alignment,0x200 -Wl,--section-alignment,0x1000 \
		-Wl,--strip-debug $(BUILD)/x2lirq98.o drivers/chipset/x2lirq98.def -o $@
	$(PYTHON) tools/pe_fixup.py --native-dll $@
