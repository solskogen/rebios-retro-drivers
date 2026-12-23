# drivers/storage_ahci/rules.mk - build rules for SATA AHCI SCSI Miniport (Win98 + Win2000 + XP x64)

TARGETS  += $(DIST)/ahci98.mpd
INF_SRCS += drivers/storage_ahci/ahci98.inf

TARGETS2K  += $(DIST2K)/ahci2k.sys
INF_SRCS2K += drivers/storage_ahci/ahci2k.inf

TARGETSXP64  += $(DISTXP64)/ahci2k.sys
INF_SRCSXP64 += drivers/storage_ahci/ahci2k.inf

TARGETSNT4  += $(DISTNT4)/ahcint4.sys

$(BUILD)/ahci98.o: drivers/storage_ahci/ahci98.c common/hwcore/ahci_core.h common/hwcore/osal.h | dirs
	$(CC) $(CFLAGS_DRV) -c $< -o $@

$(DIST)/ahci98.mpd: $(BUILD)/ahci98.o $(BUILD)/emmc_osal.o $(BUILD)/hwcore/ahci_core.o $(CRT_OBJ) tools/pe_fixup.py | dirs
	$(CC) $(LDFLAGS_SYS) $(BUILD)/ahci98.o $(BUILD)/emmc_osal.o $(BUILD)/hwcore/ahci_core.o $(CRT_OBJ) -lscsiport -o $@
	$(PYTHON) tools/pe_fixup.py $@

$(BUILD2K)/ahci2k.o: drivers/storage_ahci/ahci98.c common/hwcore/ahci_core.h common/hwcore/osal.h | dirs2k
	$(CC) $(CFLAGS_DRV2K) -c $< -o $@

$(DIST2K)/ahci2k.sys: $(BUILD2K)/ahci2k.o $(BUILD2K)/emmc_osal.o $(BUILD2K)/hwcore/ahci_core.o $(CRT_OBJ) tools/pe_fixup.py | dirs2k
	$(CC) $(LDFLAGS_SYS2K) $(BUILD2K)/ahci2k.o $(BUILD2K)/emmc_osal.o $(BUILD2K)/hwcore/ahci_core.o $(CRT_OBJ) -lscsiport -o $@
	$(PYTHON) tools/pe_fixup.py --win2k $@

$(BUILDXP64)/ahci2k.o: drivers/storage_ahci/ahci98.c common/hwcore/ahci_core.h common/hwcore/osal.h | dirsxp64
	$(CC64) $(CFLAGS_DRVXP64) -c $< -o $@

$(DISTXP64)/ahci2k.sys: $(BUILDXP64)/ahci2k.o $(BUILDXP64)/emmc_osal.o $(BUILDXP64)/hwcore/ahci_core.o $(SCSIPORT_LIB_XP64) $(CRT_OBJ_XP64) tools/pe_fixup.py | dirsxp64
	$(CC64) $(LDFLAGS_SYSXP64) $(BUILDXP64)/ahci2k.o $(BUILDXP64)/emmc_osal.o $(BUILDXP64)/hwcore/ahci_core.o $(CRT_OBJ_XP64) -lscsiport -o $@
	$(PYTHON) tools/pe_fixup.py --winxp64 $@

$(BUILDNT4)/ahcint4.o: drivers/storage_ahci/ahci98.c common/hwcore/ahci_core.h common/hwcore/osal.h | dirsnt4
	$(CC) $(CFLAGS_DRVNT4) -c $< -o $@

$(DISTNT4)/ahcint4.sys: $(BUILDNT4)/ahcint4.o $(BUILDNT4)/emmc_osal.o $(BUILDNT4)/hwcore/ahci_core.o $(CRT_OBJ) tools/pe_fixup.py | dirsnt4
	$(CC) $(LDFLAGS_SYSNT4) $(BUILDNT4)/ahcint4.o $(BUILDNT4)/emmc_osal.o $(BUILDNT4)/hwcore/ahci_core.o $(CRT_OBJ) -lscsiport -o $@
	$(PYTHON) tools/pe_fixup.py $@
