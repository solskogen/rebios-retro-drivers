# drivers/gpio_intel/rules.mk - build rules for Intel PCH GPIO (Win98 + Win2000 + XP x64)

TARGETS  += $(DIST)/gpio98.sys
INF_SRCS += drivers/gpio_intel/gpio98.inf

TARGETS2K  += $(DIST2K)/gpio2k.sys
INF_SRCS2K += drivers/gpio_intel/gpio2k.inf

TARGETSXP64  += $(DISTXP64)/gpio2k.sys
INF_SRCSXP64 += drivers/gpio_intel/gpio2k.inf

$(DIST)/gpio98.sys: drivers/gpio_intel/gpio98.c common/win98_wdm.h $(CRT_OBJ) tools/pe_fixup.py | dirs
	$(CC) $(CFLAGS_DRV) -c $< -o $(BUILD)/gpio98.o
	$(CC) $(LDFLAGS_SYS) $(BUILD)/gpio98.o $(CRT_OBJ) -lntoskrnl -lhal -o $@
	$(PYTHON) tools/pe_fixup.py $@

$(DIST2K)/gpio2k.sys: drivers/gpio_intel/gpio98.c common/win98_wdm.h $(CRT_OBJ) tools/pe_fixup.py | dirs2k
	$(CC) $(CFLAGS_DRV2K) -c $< -o $(BUILD2K)/gpio2k.o
	$(CC) $(LDFLAGS_SYS2K) $(BUILD2K)/gpio2k.o $(CRT_OBJ) -lntoskrnl -lhal -o $@
	$(PYTHON) tools/pe_fixup.py --win2k $@

$(DISTXP64)/gpio2k.sys: drivers/gpio_intel/gpio98.c common/win98_wdm.h $(CRT_OBJ_XP64) tools/pe_fixup.py | dirsxp64
	$(CC64) $(CFLAGS_DRVXP64) -c $< -o $(BUILDXP64)/gpio2k.o
	$(CC64) $(LDFLAGS_SYSXP64) $(BUILDXP64)/gpio2k.o $(CRT_OBJ_XP64) -lntoskrnl -lhal -o $@
	$(PYTHON) tools/pe_fixup.py --winxp64 $@
