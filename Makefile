# Top-level Makefile: Unified ReBIOS Retro Driver Pack
# Supported boards: Radxa X2L (boards/x2l.json), LattePanda Iota (boards/lpiota.json)
# Supported OSes:   Windows 98 / 98SE, Windows 2000 SP4 / XP (32-bit), Windows XP x64 (AMD64)
#
# Toolchains:
#   i686-w64-mingw32-*     all 32-bit WDM/NDIS/SCSIPORT/VideoPort drivers (.sys/.mpd) and installers
#   x86_64-w64-mingw32-*   all 64-bit Windows XP x64 (NT 5.2 AMD64) drivers (.sys/.dll) and installer
#   Open Watcom v2         16-bit Win98 display driver (.drv) and VxDs only (see drivers/*/rules.mk)
#
# All shared driver binaries & INFs build ONCE into build/drivers/{win98,win2k,winxp64}/.
# Per-board targets (make x2l, make lpiota, make all) stage each board's manifest into
# dist/<board>/{win98,win2k,winxp64}/, build self-contained installers, and run strict verification.

.DELETE_ON_ERROR:

CC        := i686-w64-mingw32-gcc
AS        := i686-w64-mingw32-as
DLLTOOL   := i686-w64-mingw32-dlltool
CC64      := x86_64-w64-mingw32-gcc
DLLTOOL64 := x86_64-w64-mingw32-dlltool
PYTHON    := python3

# Open Watcom v2 (installed at /opt/watcom)
WATCOM  ?= /opt/watcom
export WATCOM
WATCOM_BIN := $(WATCOM)/binl64

BUILD     := build
BUILD2K   := build2k
BUILDXP64 := buildxp64
BUILDNT4  := buildnt4
DIST_ROOT := dist

# Shared driver staging directories (compiled once per OS; referenced by drivers/*/rules.mk)
DIST      := $(BUILD)/drivers/win98
DIST2K    := $(BUILD)/drivers/win2k
DISTXP64  := $(BUILD)/drivers/winxp64
DISTNT4   := $(BUILD)/drivers/nt4

DDK_INC   := -I$(BUILD)/fix_inc -I/usr/i686-w64-mingw32/include/ddk -Icommon -Icommon/hwcore
DDK_INC64 := -I$(BUILDXP64)/fix_inc -I/usr/x86_64-w64-mingw32/include/ddk -Icommon -Icommon/hwcore

# Strict freestanding kernel flags: no CRT, no stack probes (__chkstk), i586 clean code
CFLAGS_DRV := -O2 -Wall -Wextra -Wno-unused-parameter -fno-builtin \
              -ffreestanding -fno-stack-protector -mno-stack-arg-probe \
              -fno-asynchronous-unwind-tables \
              -mpreferred-stack-boundary=2 -march=i586 -D_X86_=1 $(DDK_INC)

CFLAGS_DRV2K := $(CFLAGS_DRV) -DWIN2K
CFLAGS_DRVNT4 := $(CFLAGS_DRV2K) -DWINNT4

# Strict freestanding AMD64 kernel flags: -mno-red-zone, no MMX/x87 (keep SSE for mingw intrin-impl.h)
# Keep x64 unwind tables (.pdata/.xdata) enabled so kernel SEH unwinding works on XP x64.
CFLAGS_DRVXP64 := -O2 -Wall -Wextra -Wno-unused-parameter -fno-builtin \
                  -ffreestanding -fno-stack-protector -mno-stack-arg-probe \
                  -mno-red-zone -mno-mmx -mno-80387 \
                  -D_AMD64_=1 -D_WIN64 -DWIN2K -DWINXP64 $(DDK_INC64)

# Shared PE32/PE32+ kernel link flags (pe_fixup.py normalizes OS/Subsys, flags, checksum)
LDFLAGS_SYS := -nostdlib -shared -Wl,--subsystem,native:4.0 \
               -Wl,--entry,_DriverEntry@8 -Wl,--image-base,0x10000 \
               -Wl,--file-alignment,0x200 -Wl,--section-alignment,0x1000 \
               -Wl,--exclude-all-symbols -Wl,--strip-debug -L$(BUILD)/lib

LDFLAGS_SYS2K := -nostdlib -shared -Wl,--subsystem,native:5.0 \
                 -Wl,--entry,_DriverEntry@8 -Wl,--image-base,0x10000 \
                 -Wl,--file-alignment,0x200 -Wl,--section-alignment,0x1000 \
                 -Wl,--exclude-all-symbols -Wl,--strip-debug -L$(BUILD)/lib

LDFLAGS_SYSXP64 := -nostdlib -shared -Wl,--subsystem,native:5.2 \
                   -Wl,--entry,DriverEntry -Wl,--image-base,0x10000 \
                   -Wl,--file-alignment,0x200 -Wl,--section-alignment,0x1000 \
                   -Wl,--exclude-all-symbols -Wl,--strip-debug -L$(BUILDXP64)/lib

LDFLAGS_SYSNT4 := -nostdlib -shared -Wl,--subsystem,native:4.0 \
                  -Wl,--entry,_DriverEntry@8 -Wl,--image-base,0x10000 \
                  -Wl,--file-alignment,0x200 -Wl,--section-alignment,0x1000 \
                  -Wl,--exclude-all-symbols -Wl,--strip-debug -L$(BUILD)/lib

PORTCLS_LIB       := $(BUILD)/lib/libportcls.a
PORTCLS_LIB_XP64  := $(BUILDXP64)/lib/libportcls.a
SCSIPORT_LIB_XP64 := $(BUILDXP64)/lib/libscsiport.a
VIDEOPRT_LIB_XP64 := $(BUILDXP64)/lib/libvideoprt.a
WIN32K_LIB_XP64   := $(BUILDXP64)/lib/libwin32k.a

CRT_OBJ       := $(BUILD)/win98_crt.o
CRT_OBJ_XP64  := $(BUILDXP64)/win98_crt.o
NDIS_FIX      := $(BUILD)/fix_inc/ndis.h
NDIS_FIX_XP64 := $(BUILDXP64)/fix_inc/ndis.h
OSAL_W98      := $(BUILD)/hwcore/osal_win98.o
OSAL_W2K      := $(BUILD2K)/hwcore/osal_win98.o
OSAL_XP64     := $(BUILDXP64)/hwcore/osal_win98.o

CFLAGS_APP  := -O2 -Wall -Wextra -Wno-unused-parameter -fno-builtin \
               -ffreestanding -fno-stack-protector -mno-stack-arg-probe \
               -fno-asynchronous-unwind-tables -march=i586 -D_X86_=1

CFLAGS_APPXP64 := -O2 -Wall -Wextra -Wno-unused-parameter -fno-builtin \
                  -ffreestanding -fno-stack-protector -mno-stack-arg-probe \
                  -fno-asynchronous-unwind-tables -D_AMD64_=1 -D_WIN64 -DWINXP64

.DEFAULT_GOAL := all

TARGETS      :=
INF_SRCS     :=
TARGETS2K    :=
INF_SRCS2K   :=
TARGETSXP64  :=
INF_SRCSXP64 :=
TARGETSNT4   :=
INF_SRCSNT4  :=

include $(sort $(wildcard drivers/*/rules.mk))

DIST_INFS     := $(addprefix $(DIST)/,$(notdir $(INF_SRCS)))
DIST_INFS2K   := $(addprefix $(DIST2K)/,$(notdir $(INF_SRCS2K)))
DIST_INFSXP64 := $(addprefix $(DISTXP64)/,$(notdir $(INF_SRCSXP64)))
DIST_INFSNT4  := $(addprefix $(DISTNT4)/,$(notdir $(INF_SRCSNT4)))

# Board registry: <board_id> -> single universal multi-OS installer name (must match boards/<board_id>.json)
BOARDS := x2l lpiota

EXE_x2l    := x2l.exe
EXE_lpiota := lpiota.exe

.PHONY: all drivers drivers-win98 drivers-win2k drivers-winxp64 drivers-nt4 \
        win98 win2k winxp64 nt4 clean dirs dirs2k dirsxp64 dirsnt4 \
        infs infs2k infsxp64 infsnt4 host-tests qemu-tests analyze \
        $(BOARDS) $(addsuffix -win98,$(BOARDS)) $(addsuffix -win2k,$(BOARDS)) $(addsuffix -winxp64,$(BOARDS)) $(addsuffix -nt4,$(BOARDS))

all: $(BOARDS)

drivers: drivers-win98 drivers-win2k drivers-winxp64 drivers-nt4

drivers-win98: dirs $(NDIS_FIX) $(PORTCLS_LIB) $(CRT_OBJ) $(TARGETS) $(DIST_INFS)

drivers-win2k: dirs2k $(NDIS_FIX) $(PORTCLS_LIB) $(CRT_OBJ) $(TARGETS2K) $(DIST_INFS2K)

drivers-winxp64: dirsxp64 $(NDIS_FIX_XP64) $(PORTCLS_LIB_XP64) $(SCSIPORT_LIB_XP64) $(VIDEOPRT_LIB_XP64) $(WIN32K_LIB_XP64) $(CRT_OBJ_XP64) $(TARGETSXP64) $(DIST_INFSXP64)

drivers-nt4: dirsnt4 $(NDIS_FIX) $(CRT_OBJ) $(TARGETSNT4) $(DIST_INFSNT4)

win98: $(addsuffix -win98,$(BOARDS))

win2k: $(addsuffix -win2k,$(BOARDS))

winxp64: $(addsuffix -winxp64,$(BOARDS))

nt4: $(addsuffix -nt4,$(BOARDS))

dirs:
	@mkdir -p $(BUILD)/fix_inc $(BUILD)/hwcore $(BUILD)/lib $(DIST)

dirs2k: dirs
	@mkdir -p $(BUILD2K)/hwcore $(DIST2K)

dirsxp64:
	@mkdir -p $(BUILDXP64)/fix_inc $(BUILDXP64)/hwcore $(BUILDXP64)/lib $(DISTXP64)

dirsnt4: dirs
	@mkdir -p $(BUILDNT4)/hwcore $(DISTNT4)

# Workaround upstream mingw-w64 ndis.h bugs (missing comma & duplicate macro warning)
$(NDIS_FIX): /usr/i686-w64-mingw32/include/ddk/ndis.h | dirs
	@$(PYTHON) -c 'import sys; s=open(sys.argv[1]).read(); reps=[("IN NDIS_HANDLE  MiniportAdapterHandle\n\tIN NDIS_HANDLE  NdisLinkContext","IN NDIS_HANDLE  MiniportAdapterHandle,\n\tIN NDIS_HANDLE  NdisLinkContext"),("#define\tNDIS_PROTOCOL_ID_MAX","#undef NDIS_PROTOCOL_ID_MAX\n#define\tNDIS_PROTOCOL_ID_MAX"),("#define\tNDIS_PROTOCOL_ID_MASK","#undef NDIS_PROTOCOL_ID_MASK\n#define\tNDIS_PROTOCOL_ID_MASK")]; missing=[a for a,b in reps if a not in s]; sys.exit(f"ndis.h patch failed, missing: {missing}") if missing else None; [s:=s.replace(a,b) for a,b in reps]; open(sys.argv[2],"w").write(s)' "$<" "$@"

$(NDIS_FIX_XP64): /usr/x86_64-w64-mingw32/include/ddk/ndis.h | dirsxp64
	@$(PYTHON) -c 'import sys; s=open(sys.argv[1]).read(); reps=[("IN NDIS_HANDLE  MiniportAdapterHandle\n\tIN NDIS_HANDLE  NdisLinkContext","IN NDIS_HANDLE  MiniportAdapterHandle,\n\tIN NDIS_HANDLE  NdisLinkContext"),("#define\tNDIS_PROTOCOL_ID_MAX","#undef NDIS_PROTOCOL_ID_MAX\n#define\tNDIS_PROTOCOL_ID_MAX"),("#define\tNDIS_PROTOCOL_ID_MASK","#undef NDIS_PROTOCOL_ID_MASK\n#define\tNDIS_PROTOCOL_ID_MASK")]; missing=[a for a,b in reps if a not in s]; sys.exit(f"ndis.h (x64) patch failed, missing: {missing}") if missing else None; [s:=s.replace(a,b) for a,b in reps]; open(sys.argv[2],"w").write(s)' "$<" "$@"

$(PORTCLS_LIB): common/win98_portcls.def | dirs
	$(DLLTOOL) -k -d $< -l $@

$(PORTCLS_LIB_XP64): common/xp64_portcls.def | dirsxp64
	$(DLLTOOL64) -m i386:x86-64 -d $< -l $@

$(SCSIPORT_LIB_XP64): common/xp64_scsiport.def | dirsxp64
	$(DLLTOOL64) -m i386:x86-64 -d $< -l $@

$(VIDEOPRT_LIB_XP64): common/xp64_videoprt.def | dirsxp64
	$(DLLTOOL64) -m i386:x86-64 -d $< -l $@

$(WIN32K_LIB_XP64): common/xp64_win32k.def | dirsxp64
	$(DLLTOOL64) -m i386:x86-64 -d $< -l $@

$(CRT_OBJ): common/win98_crt.c | dirs
	$(CC) $(CFLAGS_DRV) -c $< -o $@

$(CRT_OBJ_XP64): common/win98_crt.c | dirsxp64
	$(CC64) $(CFLAGS_DRVXP64) -c $< -o $@

# Portable hardware cores (also linked into tests/qemu)
$(BUILD)/hwcore/%.o: common/hwcore/%.c $(wildcard common/hwcore/*.h) common/win98_wdm.h | dirs
	$(CC) $(CFLAGS_DRV) -c $< -o $@

$(BUILD2K)/hwcore/%.o: common/hwcore/%.c $(wildcard common/hwcore/*.h) common/win98_wdm.h | dirs2k
	$(CC) $(CFLAGS_DRV2K) -c $< -o $@

$(BUILDXP64)/hwcore/%.o: common/hwcore/%.c $(wildcard common/hwcore/*.h) common/win98_wdm.h | dirsxp64
	$(CC64) $(CFLAGS_DRVXP64) -c $< -o $@

$(BUILDNT4)/hwcore/%.o: common/hwcore/%.c $(wildcard common/hwcore/*.h) common/win98_wdm.h | dirsnt4
	$(CC) $(CFLAGS_DRVNT4) -c $< -o $@

define COPY_INF_RULE
$(2)/$(notdir $(1)): $(1) | $(3)
	cp $$< $$@
endef

define GEN_XP64_INF_RULE
$(DISTXP64)/$(notdir $(1)): $(1) tools/gen_xp64_inf.py | dirsxp64
	$(PYTHON) tools/gen_xp64_inf.py $$< $$@
endef

$(foreach f,$(INF_SRCS),$(eval $(call COPY_INF_RULE,$(f),$(DIST),dirs)))
$(foreach f,$(INF_SRCS2K),$(eval $(call COPY_INF_RULE,$(f),$(DIST2K),dirs2k)))
$(foreach f,$(INF_SRCSXP64),$(eval $(call GEN_XP64_INF_RULE,$(f))))
$(foreach f,$(INF_SRCSNT4),$(eval $(call COPY_INF_RULE,$(f),$(DISTNT4),dirsnt4)))

infs: $(DIST_INFS)

infs2k: $(DIST_INFS2K)

infsxp64: $(DIST_INFSXP64)

infsnt4: $(DIST_INFSNT4)

# Per-board packaging, installer compilation, and static verification
define BOARD_RULES
$(BUILD)/boards/$(1)/win98/payload_data.c: boards/$(1).json $(TARGETS) $(DIST_INFS) installer/pack_payload.py | dirs
	@mkdir -p $(BUILD)/boards/$(1)/win98 $(DIST_ROOT)/$(1)/win98
	$(PYTHON) installer/pack_payload.py --board boards/$(1).json --os win98 --stage-dist $(DIST_ROOT)/$(1)/win98 $(DIST) $(BUILD)/boards/$(1)/win98/payload_data.h $$@

$(BUILD)/boards/$(1)/win98/payload_data.o: $(BUILD)/boards/$(1)/win98/payload_data.c
	$(CC) $(CFLAGS_APP) -I$(BUILD)/boards/$(1)/win98 -c $$< -o $$@

$(BUILD)/boards/$(1)/win98/inst98.o: installer/inst98.c installer/cli_parse.h common/nvme98_prof.h common/fat_trim.h $(BUILD)/boards/$(1)/win98/payload_data.c
	$(CC) $(CFLAGS_APP) -I$(BUILD)/boards/$(1)/win98 -c $$< -o $$@

$(BUILD)/boards/$(1)/win98/inst98.exe: $(BUILD)/boards/$(1)/win98/inst98.o $(BUILD)/boards/$(1)/win98/payload_data.o $(CRT_OBJ) tools/pe_fixup.py
	$(CC) -nostdlib -Wl,--subsystem,windows:4.0 -Wl,--entry,_WinMainCRTStartup@0 -Wl,--strip-debug \
		$(BUILD)/boards/$(1)/win98/inst98.o $(BUILD)/boards/$(1)/win98/payload_data.o $(CRT_OBJ) \
		-lkernel32 -luser32 -lgdi32 -ladvapi32 -o $$@
	$(PYTHON) tools/pe_fixup.py --gui $$@

$(1)-win98: drivers-win98 $(BUILD)/boards/$(1)/win98/inst98.exe
	$(PYTHON) tools/verify_win98.py --board boards/$(1).json --installer $(BUILD)/boards/$(1)/win98/inst98.exe $(DIST_ROOT)/$(1)/win98

$(BUILD)/boards/$(1)/win2k/payload_data.c: boards/$(1).json $(TARGETS2K) $(DIST_INFS2K) installer/pack_payload.py | dirs2k
	@mkdir -p $(BUILD)/boards/$(1)/win2k $(DIST_ROOT)/$(1)/win2k
	$(PYTHON) installer/pack_payload.py --board boards/$(1).json --os win2k --stage-dist $(DIST_ROOT)/$(1)/win2k $(DIST2K) $(BUILD)/boards/$(1)/win2k/payload_data.h $$@

$(BUILD)/boards/$(1)/win2k/payload_data.o: $(BUILD)/boards/$(1)/win2k/payload_data.c
	$(CC) $(CFLAGS_APP) -I$(BUILD)/boards/$(1)/win2k -c $$< -o $$@

$(BUILD)/boards/$(1)/win2k/inst2k.o: installer/inst2k.c installer/cli_parse.h installer/nt_trim.h common/fat_trim.h $(BUILD)/boards/$(1)/win2k/payload_data.c
	$(CC) $(CFLAGS_APP) -Icommon -Iinstaller -I$(BUILD)/boards/$(1)/win2k -c $$< -o $$@

$(BUILD)/boards/$(1)/win2k/inst2k.exe: $(BUILD)/boards/$(1)/win2k/inst2k.o $(BUILD)/boards/$(1)/win2k/payload_data.o $(CRT_OBJ) tools/pe_fixup.py
	$(CC) -nostdlib -Wl,--subsystem,windows:5.0 -Wl,--entry,_WinMainCRTStartup@0 -Wl,--strip-debug \
		$(BUILD)/boards/$(1)/win2k/inst2k.o $(BUILD)/boards/$(1)/win2k/payload_data.o $(CRT_OBJ) \
		-lkernel32 -luser32 -lgdi32 -ladvapi32 -lsetupapi -lnewdev -o $$@
	$(PYTHON) tools/pe_fixup.py --win2k --gui $$@

$(1)-win2k: drivers-win2k $(BUILD)/boards/$(1)/win2k/inst2k.exe
	$(PYTHON) tools/verify_win2k.py --board boards/$(1).json --installer $(BUILD)/boards/$(1)/win2k/inst2k.exe $(DIST_ROOT)/$(1)/win2k

$(BUILD)/boards/$(1)/winxp64/payload_data.c: boards/$(1).json $(TARGETSXP64) $(DIST_INFSXP64) installer/pack_payload.py | dirsxp64
	@mkdir -p $(BUILD)/boards/$(1)/winxp64 $(DIST_ROOT)/$(1)/winxp64
	$(PYTHON) installer/pack_payload.py --board boards/$(1).json --os winxp64 --stage-dist $(DIST_ROOT)/$(1)/winxp64 $(DISTXP64) $(BUILD)/boards/$(1)/winxp64/payload_data.h $$@

$(BUILD)/boards/$(1)/winxp64/payload_data.o: $(BUILD)/boards/$(1)/winxp64/payload_data.c
	$(CC64) $(CFLAGS_APPXP64) -I$(BUILD)/boards/$(1)/winxp64 -c $$< -o $$@

$(BUILD)/boards/$(1)/winxp64/instxp64.o: installer/inst2k.c installer/cli_parse.h installer/nt_trim.h common/fat_trim.h $(BUILD)/boards/$(1)/winxp64/payload_data.c
	$(CC64) $(CFLAGS_APPXP64) -Icommon -Iinstaller -I$(BUILD)/boards/$(1)/winxp64 -c $$< -o $$@

$(BUILD)/boards/$(1)/winxp64/instxp64.exe: $(BUILD)/boards/$(1)/winxp64/instxp64.o $(BUILD)/boards/$(1)/winxp64/payload_data.o $(CRT_OBJ_XP64) tools/pe_fixup.py
	$(CC64) -nostdlib -Wl,--subsystem,windows:5.2 -Wl,--entry,WinMainCRTStartup -Wl,--strip-debug \
		$(BUILD)/boards/$(1)/winxp64/instxp64.o $(BUILD)/boards/$(1)/winxp64/payload_data.o $(CRT_OBJ_XP64) \
		-lkernel32 -luser32 -lgdi32 -ladvapi32 -lsetupapi -lnewdev -o $$@
	$(PYTHON) tools/pe_fixup.py --winxp64 --gui $$@

$(1)-winxp64: drivers-winxp64 $(BUILD)/boards/$(1)/winxp64/instxp64.exe
	$(PYTHON) tools/verify_winxp64.py --board boards/$(1).json --installer $(BUILD)/boards/$(1)/winxp64/instxp64.exe $(DIST_ROOT)/$(1)/winxp64

$(BUILD)/boards/$(1)/nt4/payload_data.c: boards/$(1).json $(TARGETSNT4) $(DIST_INFSNT4) installer/pack_payload.py | dirsnt4
	@mkdir -p $(BUILD)/boards/$(1)/nt4 $(DIST_ROOT)/$(1)/nt4
	$(PYTHON) installer/pack_payload.py --board boards/$(1).json --os nt4 --stage-dist $(DIST_ROOT)/$(1)/nt4 $(DISTNT4) $(BUILD)/boards/$(1)/nt4/payload_data.h $$@

$(BUILD)/boards/$(1)/nt4/payload_data.o: $(BUILD)/boards/$(1)/nt4/payload_data.c
	$(CC) $(CFLAGS_APP) -I$(BUILD)/boards/$(1)/nt4 -c $$< -o $$@

$(BUILD)/boards/$(1)/nt4/instnt4.o: installer/instnt4.c installer/cli_parse.h installer/nt_trim.h common/fat_trim.h $(BUILD)/boards/$(1)/nt4/payload_data.c
	$(CC) $(CFLAGS_APP) -Icommon -Iinstaller -I$(BUILD)/boards/$(1)/nt4 -c $$< -o $$@

$(BUILD)/boards/$(1)/nt4/instnt4.exe: $(BUILD)/boards/$(1)/nt4/instnt4.o $(BUILD)/boards/$(1)/nt4/payload_data.o $(CRT_OBJ) tools/pe_fixup.py
	$(CC) -nostdlib -Wl,--subsystem,windows:4.0 -Wl,--entry,_WinMainCRTStartup@0 -Wl,--strip-debug \
		$(BUILD)/boards/$(1)/nt4/instnt4.o $(BUILD)/boards/$(1)/nt4/payload_data.o $(CRT_OBJ) \
		-lkernel32 -luser32 -lgdi32 -ladvapi32 -o $$@
	$(PYTHON) tools/pe_fixup.py --gui $$@

$(1)-nt4: drivers-nt4 $(BUILD)/boards/$(1)/nt4/instnt4.exe
	$(PYTHON) tools/verify_nt4.py --board boards/$(1).json --installer $(BUILD)/boards/$(1)/nt4/instnt4.exe $(DIST_ROOT)/$(1)/nt4

$(BUILD)/boards/$(1)/universal/universal_payload.c: boards/$(1).json $(BUILD)/boards/$(1)/win98/inst98.exe $(BUILD)/boards/$(1)/nt4/instnt4.exe $(BUILD)/boards/$(1)/win2k/inst2k.exe $(BUILD)/boards/$(1)/winxp64/instxp64.exe installer/pack_universal.py
	@mkdir -p $(BUILD)/boards/$(1)/universal
	$(PYTHON) installer/pack_universal.py --board boards/$(1).json \
		$(BUILD)/boards/$(1)/win98/inst98.exe \
		$(BUILD)/boards/$(1)/nt4/instnt4.exe \
		$(BUILD)/boards/$(1)/win2k/inst2k.exe \
		$(BUILD)/boards/$(1)/winxp64/instxp64.exe \
		$(BUILD)/boards/$(1)/universal/universal_payload.h $$@

$(BUILD)/boards/$(1)/universal/universal_payload.o: $(BUILD)/boards/$(1)/universal/universal_payload.c
	$(CC) $(CFLAGS_APP) -I$(BUILD)/boards/$(1)/universal -c $$< -o $$@

$(BUILD)/boards/$(1)/universal/inst_universal.o: installer/inst_universal.c installer/unilz.h installer/cli_parse.h $(BUILD)/boards/$(1)/universal/universal_payload.c
	$(CC) $(CFLAGS_APP) -Iinstaller -I$(BUILD)/boards/$(1)/universal -c $$< -o $$@

$(DIST_ROOT)/$(1)/$(EXE_$(1)): $(BUILD)/boards/$(1)/universal/inst_universal.o $(BUILD)/boards/$(1)/universal/universal_payload.o $(CRT_OBJ) tools/pe_fixup.py
	@mkdir -p $(DIST_ROOT)/$(1)
	$(CC) -nostdlib -Wl,--subsystem,windows:4.0 -Wl,--entry,_WinMainCRTStartup@0 -Wl,--strip-debug \
		$(BUILD)/boards/$(1)/universal/inst_universal.o $(BUILD)/boards/$(1)/universal/universal_payload.o $(CRT_OBJ) \
		-lkernel32 -luser32 -o $$@
	$(PYTHON) tools/pe_fixup.py --gui $$@

$(1): $(1)-win98 $(1)-win2k $(1)-winxp64 $(1)-nt4 $(DIST_ROOT)/$(1)/$(EXE_$(1))
	$(PYTHON) tools/verify_win98.py --exe-only $(DIST_ROOT)/$(1)/$(EXE_$(1))
	$(PYTHON) tools/verify_nt4.py --exe-only $(DIST_ROOT)/$(1)/$(EXE_$(1))
endef

$(foreach b,$(BOARDS),$(eval $(call BOARD_RULES,$(b))))

HOST_CC     ?= gcc
HOST_CFLAGS := -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined
HOST_VMHAL_CFLAGS := -m32 -O2 -g -Wall -Wextra -Werror -Wno-unused-parameter -fsanitize=address,undefined \
                     -D_X86_=1 -D_WIN32 -D__MINGW32__ -D__int64='long long' \
                     -D__cdecl='__attribute__((cdecl))' -D__stdcall='__attribute__((stdcall))' \
                     -D__fastcall='__attribute__((fastcall))' -D'__declspec(x)=' \
                     -DWINAPI='__attribute__((stdcall))' \
                     -DCreateFileA=mock_CreateFileA -DDeviceIoControl=mock_DeviceIoControl \
                     -DCloseHandle=mock_CloseHandle -DGetCurrentProcessId=mock_GetCurrentProcessId \
                     -DGetTickCount=mock_GetTickCount -DSleep=mock_Sleep \
                     -DDisableThreadLibraryCalls=mock_DisableThreadLibraryCalls \
                     -isystem /usr/i686-w64-mingw32/include -Idrivers/display_igfx -Idrivers/display_igfx2k

host-tests: $(BUILD2K)/igfx_d3d_rast.o $(BUILDXP64)/igfx_d3d_rast.o $(BUILD)/boards/x2l/universal/universal_payload.c
	@mkdir -p $(BUILD)/host_tests
	$(HOST_CC) $(HOST_CFLAGS) -Idrivers/display_igfx2k tests/host/test_d3d_rast.c drivers/display_igfx2k/igfx_d3d_rast.c -o $(BUILD)/host_tests/test_d3d_rast
	$(BUILD)/host_tests/test_d3d_rast
	$(HOST_CC) $(HOST_CFLAGS) -Icommon tests/host/test_rebios_mtrr.c -o $(BUILD)/host_tests/test_rebios_mtrr
	$(BUILD)/host_tests/test_rebios_mtrr
	$(HOST_CC) $(HOST_CFLAGS) -Idrivers/audio_hda tests/host/test_hdant4_ring.c -o $(BUILD)/host_tests/test_hdant4_ring
	$(BUILD)/host_tests/test_hdant4_ring
	$(HOST_CC) $(HOST_CFLAGS) -Idrivers/audio_hda tests/host/test_hdant4_synth.c -o $(BUILD)/host_tests/test_hdant4_synth
	$(BUILD)/host_tests/test_hdant4_synth
	$(HOST_CC) $(HOST_CFLAGS) -Icommon tests/host/test_igfxnt4d_clip.c -o $(BUILD)/host_tests/test_igfxnt4d_clip
	$(BUILD)/host_tests/test_igfxnt4d_clip
	$(HOST_CC) $(HOST_CFLAGS) -msse4.1 -mfpmath=sse -D__IGFXGL_HOST_TEST__=1 -Idrivers/opengl_nt4 -c drivers/opengl_nt4/igfxgl_sse41.c -o $(BUILD)/host_tests/igfxgl_sse41.o
	$(HOST_CC) $(HOST_CFLAGS) -mavx2 -mfma -mfpmath=sse -D__IGFXGL_HOST_TEST__=1 -Idrivers/opengl_nt4 -c drivers/opengl_nt4/igfxgl_avx2.c -o $(BUILD)/host_tests/igfxgl_avx2.o
	$(HOST_CC) $(HOST_CFLAGS) -mmmx -msse2 -D__IGFXGL_HOST_TEST__=1 -Idrivers/opengl_nt4 tests/host/test_igfxgl_rast.c drivers/opengl_nt4/igfxgl_rast.c drivers/opengl_nt4/igfxgl_mmx.c drivers/opengl_nt4/igfxgl_sse2.c $(BUILD)/host_tests/igfxgl_sse41.o $(BUILD)/host_tests/igfxgl_avx2.o -o $(BUILD)/host_tests/test_igfxgl_rast
	$(BUILD)/host_tests/test_igfxgl_rast
	$(HOST_CC) $(HOST_CFLAGS) -DOSAL_MOCK_MMIO -Icommon/hwcore tests/host/test_sdhci_hs.c common/hwcore/sdhci_core.c -o $(BUILD)/host_tests/test_sdhci_hs
	$(BUILD)/host_tests/test_sdhci_hs
	$(HOST_CC) $(HOST_CFLAGS) -DOSAL_MOCK_MMIO -Icommon/hwcore tests/host/test_nvme_core.c common/hwcore/nvme_core.c -o $(BUILD)/host_tests/test_nvme_core
	$(BUILD)/host_tests/test_nvme_core
	$(HOST_CC) $(HOST_VMHAL_CFLAGS) tests/host/test_vmhal9x.c drivers/display_igfx/vmhal9x.c drivers/display_igfx2k/igfx_d3d_rast.c -o $(BUILD)/host_tests/test_vmhal9x
	$(BUILD)/host_tests/test_vmhal9x
	$(HOST_CC) $(HOST_CFLAGS) -pthread -DILF_HOST_TEST=1 -Idrivers/cpu_simd tests/host/test_winsimd_core.c drivers/cpu_simd/core.c drivers/cpu_simd/ctxguard.c -o $(BUILD)/host_tests/test_winsimd_core
	$(BUILD)/host_tests/test_winsimd_core
	$(HOST_CC) $(HOST_CFLAGS) -Iinstaller -I$(BUILD)/boards/x2l/universal tests/host/test_unilz.c $(BUILD)/boards/x2l/universal/universal_payload.c -o $(BUILD)/host_tests/test_unilz
	$(BUILD)/host_tests/test_unilz
	$(HOST_CC) $(HOST_CFLAGS) -Iinstaller tests/host/test_cli_parse.c -o $(BUILD)/host_tests/test_cli_parse
	$(BUILD)/host_tests/test_cli_parse
	$(HOST_CC) $(HOST_CFLAGS) -Icommon tests/host/test_fat_trim.c -o $(BUILD)/host_tests/test_fat_trim
	$(BUILD)/host_tests/test_fat_trim
	$(PYTHON) tools/verify_abi.py
	$(PYTHON) tools/verify_manifests.py

# Bare-metal hardware-core tests in QEMU (no Windows needed)
qemu-tests:
	$(MAKE) -C tests/qemu check

compile_commands.json: $(NDIS_FIX) $(NDIS_FIX_XP64) $(BUILD)/boards/x2l/win98/payload_data.c $(BUILD)/boards/x2l/winxp64/payload_data.c $(BUILD)/boards/x2l/nt4/payload_data.c $(BUILD)/boards/x2l/universal/universal_payload.c tools/gen_compile_commands.py
	$(PYTHON) tools/gen_compile_commands.py $@

analyze: compile_commands.json tools/analyze.py
	$(PYTHON) tools/analyze.py

clean:
	rm -rf $(BUILD) $(BUILD2K) $(BUILDXP64) $(BUILDNT4) $(DIST_ROOT)
	$(MAKE) -C tests/qemu clean
