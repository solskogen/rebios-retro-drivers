# SPDX-License-Identifier: GPL-3.0-or-later
# drivers/cpu_simd/rules.mk - Strictly isolated GPL-3.0 WINSIMD build rules
#
# License isolation invariant:
#   - Strips -Icommon and -Icommon/hwcore from compiler flags
#   - Never links $(CRT_OBJ) or $(OSAL_*) from common/
#   - Produces standalone binaries (winsimd.vxd, winsimdnt4.sys, winsimd2k.sys, winsinfo.exe)

WINSIMD_CFLAGS_VXD  := $(filter-out -Icommon -Icommon/hwcore,$(CFLAGS_DRV)) \
                       -mno-mmx -mno-sse -mno-sse2 -mno-80387 -DWINSIMD_VXD=1 -Idrivers/cpu_simd
WINSIMD_CFLAGS_NT4  := $(filter-out -Icommon -Icommon/hwcore,$(CFLAGS_DRVNT4)) \
                       -mno-mmx -mno-sse -mno-sse2 -mno-80387 -Idrivers/cpu_simd
WINSIMD_CFLAGS_2K   := $(filter-out -Icommon -Icommon/hwcore,$(CFLAGS_DRV2K)) \
                       -mno-mmx -mno-sse -mno-sse2 -mno-80387 -Idrivers/cpu_simd
WINSIMD_CFLAGS_XP64 := $(filter-out -Icommon -Icommon/hwcore,$(CFLAGS_DRVXP64)) \
                       -Idrivers/cpu_simd
WINSIMD_CFLAGS_APP  := $(CFLAGS_APP) -Idrivers/cpu_simd
WINSIMD_CFLAGS_APP64 := $(CFLAGS_APPXP64) -Idrivers/cpu_simd

TARGETS     += $(DIST)/winsimd.vxd $(DIST)/winsinfo.exe
TARGETS2K   += $(DIST2K)/winsimd2k.sys $(DIST2K)/winsinfo.exe
TARGETSXP64 += $(DISTXP64)/winsimd2k.sys $(DISTXP64)/winsinfo.exe
TARGETSNT4  += $(DISTNT4)/winsimdnt4.sys $(DISTNT4)/winsinfo.exe

WINSIMD_HDRS := drivers/cpu_simd/ilf.h \
                drivers/cpu_simd/ctxguard.h \
                drivers/cpu_simd/lowlevel.h

# ---- Windows NT 4.0 (x86): winsimdnt4.sys ----
$(DISTNT4)/winsimdnt4.sys: drivers/cpu_simd/core.c \
                           drivers/cpu_simd/ctxguard.c \
                           drivers/cpu_simd/winsimd_nt.c \
                           drivers/cpu_simd/winsimd_x86.S \
                           $(WINSIMD_HDRS) \
                           tools/pe_fixup.py | dirsnt4
	@mkdir -p $(BUILDNT4)/winsimd
	$(CC) $(WINSIMD_CFLAGS_NT4) -c drivers/cpu_simd/core.c -o $(BUILDNT4)/winsimd/core.o
	$(CC) $(WINSIMD_CFLAGS_NT4) -c drivers/cpu_simd/ctxguard.c -o $(BUILDNT4)/winsimd/ctxguard.o
	$(CC) $(WINSIMD_CFLAGS_NT4) -c drivers/cpu_simd/winsimd_nt.c -o $(BUILDNT4)/winsimd/winsimd_nt.o
	$(CC) -c drivers/cpu_simd/winsimd_x86.S -o $(BUILDNT4)/winsimd/winsimd_x86.o
	$(CC) $(LDFLAGS_SYSNT4) \
	      $(BUILDNT4)/winsimd/core.o \
	      $(BUILDNT4)/winsimd/ctxguard.o \
	      $(BUILDNT4)/winsimd/winsimd_nt.o \
	      $(BUILDNT4)/winsimd/winsimd_x86.o \
	      -lntoskrnl -lhal -o $@
	$(PYTHON) tools/pe_fixup.py $@

# ---- Windows 2000 SP4 / XP (x86): winsimd2k.sys ----
$(DIST2K)/winsimd2k.sys: drivers/cpu_simd/core.c \
                         drivers/cpu_simd/ctxguard.c \
                         drivers/cpu_simd/winsimd_nt.c \
                         drivers/cpu_simd/winsimd_x86.S \
                         $(WINSIMD_HDRS) \
                         tools/pe_fixup.py | dirs2k
	@mkdir -p $(BUILD2K)/winsimd
	$(CC) $(WINSIMD_CFLAGS_2K) -c drivers/cpu_simd/core.c -o $(BUILD2K)/winsimd/core.o
	$(CC) $(WINSIMD_CFLAGS_2K) -c drivers/cpu_simd/ctxguard.c -o $(BUILD2K)/winsimd/ctxguard.o
	$(CC) $(WINSIMD_CFLAGS_2K) -c drivers/cpu_simd/winsimd_nt.c -o $(BUILD2K)/winsimd/winsimd_nt.o
	$(CC) -c drivers/cpu_simd/winsimd_x86.S -o $(BUILD2K)/winsimd/winsimd_x86.o
	$(CC) $(LDFLAGS_SYS2K) \
	      $(BUILD2K)/winsimd/core.o \
	      $(BUILD2K)/winsimd/ctxguard.o \
	      $(BUILD2K)/winsimd/winsimd_nt.o \
	      $(BUILD2K)/winsimd/winsimd_x86.o \
	      -lntoskrnl -lhal -o $@
	$(PYTHON) tools/pe_fixup.py --win2k $@

# ---- Windows XP x64 (AMD64): winsimd2k.sys ----
$(DISTXP64)/winsimd2k.sys: drivers/cpu_simd/core.c \
                           drivers/cpu_simd/ctxguard.c \
                           drivers/cpu_simd/winsimd_nt.c \
                           drivers/cpu_simd/winsimd_x64.S \
                           $(WINSIMD_HDRS) \
                           tools/pe_fixup.py | dirsxp64
	@mkdir -p $(BUILDXP64)/winsimd
	$(CC64) $(WINSIMD_CFLAGS_XP64) -c drivers/cpu_simd/core.c -o $(BUILDXP64)/winsimd/core.o
	$(CC64) $(WINSIMD_CFLAGS_XP64) -c drivers/cpu_simd/ctxguard.c -o $(BUILDXP64)/winsimd/ctxguard.o
	$(CC64) $(WINSIMD_CFLAGS_XP64) -c drivers/cpu_simd/winsimd_nt.c -o $(BUILDXP64)/winsimd/winsimd_nt.o
	$(CC64) -c drivers/cpu_simd/winsimd_x64.S -o $(BUILDXP64)/winsimd/winsimd_x64.o
	$(CC64) $(LDFLAGS_SYSXP64) \
	        $(BUILDXP64)/winsimd/core.o \
	        $(BUILDXP64)/winsimd/ctxguard.o \
	        $(BUILDXP64)/winsimd/winsimd_nt.o \
	        $(BUILDXP64)/winsimd/winsimd_x64.o \
	        -lntoskrnl -lhal -o $@
	$(PYTHON) tools/pe_fixup.py --winxp64 $@

# ---- Windows 98 / 98SE (Single-object LCOD LE VxD via MinGW + GAS + pe2le.py): winsimd.vxd ----
$(DIST)/winsimd.vxd: drivers/cpu_simd/core.c \
                     drivers/cpu_simd/ctxguard.c \
                     drivers/cpu_simd/winsimd_vxd.c \
                     drivers/cpu_simd/winsimd_x86.S \
                     drivers/cpu_simd/pe2le.py \
                     $(WINSIMD_HDRS) | dirs
	@mkdir -p $(BUILD)/winsimd_vxd
	$(CC) $(WINSIMD_CFLAGS_VXD) -c drivers/cpu_simd/core.c -o $(BUILD)/winsimd_vxd/core.o
	$(CC) $(WINSIMD_CFLAGS_VXD) -c drivers/cpu_simd/ctxguard.c -o $(BUILD)/winsimd_vxd/ctxguard.o
	$(CC) $(WINSIMD_CFLAGS_VXD) -c drivers/cpu_simd/winsimd_vxd.c -o $(BUILD)/winsimd_vxd/vxd.o
	$(CC) -DWINSIMD_VXD=1 -c drivers/cpu_simd/winsimd_x86.S -o $(BUILD)/winsimd_vxd/winsimd_x86.o
	$(CC) -nostdlib -shared -Wl,--image-base,0x10000000 \
	      -Wl,--section-alignment,0x1000 -Wl,--file-alignment,0x200 \
	      -Wl,--entry,_WinsimdControlProc -Wl,--exclude-all-symbols -Wl,--strip-debug \
	      $(BUILD)/winsimd_vxd/winsimd_x86.o \
	      $(BUILD)/winsimd_vxd/core.o \
	      $(BUILD)/winsimd_vxd/ctxguard.o \
	      $(BUILD)/winsimd_vxd/vxd.o \
	      -o $(BUILD)/winsimd_vxd/winsimd_pe.dll
	$(PYTHON) drivers/cpu_simd/pe2le.py $(BUILD)/winsimd_vxd/winsimd_pe.dll $@

# ---- Standalone WINSINFO.EXE Utility (32-bit for Win98/NT4/Win2k, 64-bit for XP x64) ----
$(DIST)/winsinfo.exe: drivers/cpu_simd/winsinfo.c $(WINSIMD_HDRS) tools/pe_fixup.py | dirs
	@mkdir -p $(BUILD)/winsimd
	$(CC) $(WINSIMD_CFLAGS_APP) -c $< -o $(BUILD)/winsimd/winsinfo.o
	$(CC) -nostdlib -Wl,--subsystem,windows:4.0 -Wl,--entry,_WinMainCRTStartup@0 -Wl,--strip-debug \
	      $(BUILD)/winsimd/winsinfo.o -lkernel32 -luser32 -lgdi32 -ladvapi32 -o $@
	$(PYTHON) tools/pe_fixup.py --gui $@

$(DISTNT4)/winsinfo.exe: $(DIST)/winsinfo.exe | dirsnt4
	cp $< $@

$(DIST2K)/winsinfo.exe: drivers/cpu_simd/winsinfo.c $(WINSIMD_HDRS) tools/pe_fixup.py | dirs2k
	@mkdir -p $(BUILD2K)/winsimd
	$(CC) $(WINSIMD_CFLAGS_APP) -c $< -o $(BUILD2K)/winsimd/winsinfo.o
	$(CC) -nostdlib -Wl,--subsystem,windows:5.0 -Wl,--entry,_WinMainCRTStartup@0 -Wl,--strip-debug \
	      $(BUILD2K)/winsimd/winsinfo.o -lkernel32 -luser32 -lgdi32 -ladvapi32 -o $@
	$(PYTHON) tools/pe_fixup.py --win2k --gui $@

$(DISTXP64)/winsinfo.exe: drivers/cpu_simd/winsinfo.c $(WINSIMD_HDRS) tools/pe_fixup.py | dirsxp64
	@mkdir -p $(BUILDXP64)/winsimd
	$(CC64) $(WINSIMD_CFLAGS_APP64) -c $< -o $(BUILDXP64)/winsimd/winsinfo.o
	$(CC64) -nostdlib -Wl,--subsystem,windows:5.2 -Wl,--entry,WinMainCRTStartup -Wl,--strip-debug \
	        $(BUILDXP64)/winsimd/winsinfo.o -lkernel32 -luser32 -lgdi32 -ladvapi32 -o $@
	$(PYTHON) tools/pe_fixup.py --winxp64 --gui $@
