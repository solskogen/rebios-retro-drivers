# drivers/uart_lpss/rules.mk - build rules for Intel Gemini Lake LPSS UART (Win98 + Win2000 + XP x64)

TARGETS  += $(DIST)/uartdw98.sys
INF_SRCS += drivers/uart_lpss/uartdw98.inf

TARGETS2K  += $(DIST2K)/uartdw2k.sys
INF_SRCS2K += drivers/uart_lpss/uartdw2k.inf

TARGETSXP64  += $(DISTXP64)/uartdw2k.sys
INF_SRCSXP64 += drivers/uart_lpss/uartdw2k.inf

$(DIST)/uartdw98.sys: drivers/uart_lpss/uartdw98.c common/win98_wdm.h $(CRT_OBJ) tools/pe_fixup.py | dirs
	$(CC) $(CFLAGS_DRV) -c $< -o $(BUILD)/uartdw98.o
	$(CC) $(LDFLAGS_SYS) $(BUILD)/uartdw98.o $(CRT_OBJ) -lntoskrnl -lhal -o $@
	$(PYTHON) tools/pe_fixup.py $@

$(DIST2K)/uartdw2k.sys: drivers/uart_lpss/uartdw98.c common/win98_wdm.h $(CRT_OBJ) tools/pe_fixup.py | dirs2k
	$(CC) $(CFLAGS_DRV2K) -c $< -o $(BUILD2K)/uartdw2k.o
	$(CC) $(LDFLAGS_SYS2K) $(BUILD2K)/uartdw2k.o $(CRT_OBJ) -lntoskrnl -lhal -o $@
	$(PYTHON) tools/pe_fixup.py --win2k $@

$(DISTXP64)/uartdw2k.sys: drivers/uart_lpss/uartdw98.c common/win98_wdm.h $(CRT_OBJ_XP64) tools/pe_fixup.py | dirsxp64
	$(CC64) $(CFLAGS_DRVXP64) -c $< -o $(BUILDXP64)/uartdw2k.o
	$(CC64) $(LDFLAGS_SYSXP64) $(BUILDXP64)/uartdw2k.o $(CRT_OBJ_XP64) -lntoskrnl -lhal -o $@
	$(PYTHON) tools/pe_fixup.py --winxp64 $@
