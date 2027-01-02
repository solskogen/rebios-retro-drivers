# drivers/storage_nvme/rules.mk - build rules for NVMe SCSI Miniport (Win98 + Win2000 + XP x64)

TARGETS  += $(DIST)/nvme98.mpd
INF_SRCS += drivers/storage_nvme/nvme98.inf

TARGETS2K  += $(DIST2K)/nvme2k.sys
INF_SRCS2K += drivers/storage_nvme/nvme2k.inf

TARGETSXP64  += $(DISTXP64)/nvme2k.sys
INF_SRCSXP64 += drivers/storage_nvme/nvme2k.inf

TARGETSNT4  += $(DISTNT4)/nvment4.sys

$(BUILD)/nvme98.o: drivers/storage_nvme/nvme98.c common/hwcore/nvme_core.h common/hwcore/osal.h common/rebios_mtrr.h common/nvme98_prof.h common/fat_trim.h | dirs
	$(CC) $(CFLAGS_DRV) -c $< -o $@

$(DIST)/nvme98.mpd: $(BUILD)/nvme98.o $(BUILD)/emmc_osal.o $(BUILD)/hwcore/nvme_core.o $(CRT_OBJ) tools/pe_fixup.py | dirs
	$(CC) $(LDFLAGS_SYS) $(BUILD)/nvme98.o $(BUILD)/emmc_osal.o $(BUILD)/hwcore/nvme_core.o $(CRT_OBJ) -lscsiport -o $@
	$(PYTHON) tools/pe_fixup.py $@

$(BUILD2K)/nvme2k.o: drivers/storage_nvme/nvme98.c common/hwcore/nvme_core.h common/hwcore/osal.h common/fat_trim.h | dirs2k
	$(CC) $(CFLAGS_DRV2K) -c $< -o $@

$(DIST2K)/nvme2k.sys: $(BUILD2K)/nvme2k.o $(BUILD2K)/emmc_osal.o $(BUILD2K)/hwcore/nvme_core.o $(CRT_OBJ) tools/pe_fixup.py | dirs2k
	$(CC) $(LDFLAGS_SYS2K) $(BUILD2K)/nvme2k.o $(BUILD2K)/emmc_osal.o $(BUILD2K)/hwcore/nvme_core.o $(CRT_OBJ) -lscsiport -o $@
	$(PYTHON) tools/pe_fixup.py --win2k $@

$(BUILDXP64)/nvme2k.o: drivers/storage_nvme/nvme98.c common/hwcore/nvme_core.h common/hwcore/osal.h common/fat_trim.h | dirsxp64
	$(CC64) $(CFLAGS_DRVXP64) -c $< -o $@

$(DISTXP64)/nvme2k.sys: $(BUILDXP64)/nvme2k.o $(BUILDXP64)/emmc_osal.o $(BUILDXP64)/hwcore/nvme_core.o $(SCSIPORT_LIB_XP64) $(CRT_OBJ_XP64) tools/pe_fixup.py | dirsxp64
	$(CC64) $(LDFLAGS_SYSXP64) $(BUILDXP64)/nvme2k.o $(BUILDXP64)/emmc_osal.o $(BUILDXP64)/hwcore/nvme_core.o $(CRT_OBJ_XP64) -lscsiport -o $@
	$(PYTHON) tools/pe_fixup.py --winxp64 $@

$(BUILDNT4)/nvment4.o: drivers/storage_nvme/nvme98.c common/hwcore/nvme_core.h common/hwcore/osal.h common/fat_trim.h | dirsnt4
	$(CC) $(CFLAGS_DRVNT4) -c $< -o $@

$(DISTNT4)/nvment4.sys: $(BUILDNT4)/nvment4.o $(BUILDNT4)/emmc_osal.o $(BUILDNT4)/hwcore/nvme_core.o $(CRT_OBJ) tools/pe_fixup.py | dirsnt4
	$(CC) $(LDFLAGS_SYSNT4) $(BUILDNT4)/nvment4.o $(BUILDNT4)/emmc_osal.o $(BUILDNT4)/hwcore/nvme_core.o $(CRT_OBJ) -lscsiport -o $@
	$(PYTHON) tools/pe_fixup.py $@
