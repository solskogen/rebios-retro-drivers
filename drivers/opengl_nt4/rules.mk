# drivers/opengl_nt4/rules.mk - 4-Core MMX/SSE2 OpenGL 1.1+ ICD
#   - Windows 98 / 98SE (x86):       igfxgl98.dll
#   - Windows NT 4.0 (x86):          igfxglnt4.dll
#   - Windows 2000 SP4 / XP (x86):   igfxgl2k.dll
#   - Windows XP x64 (AMD64+WOW64):  igfxgl2k.dll (64-bit) + igfxgl32.dll (32-bit SysWOW64)

TARGETS     += $(DIST)/igfxgl98.dll
TARGETSNT4  += $(DISTNT4)/igfxglnt4.dll
TARGETS2K   += $(DIST2K)/igfxgl2k.dll
TARGETSXP64 += $(DISTXP64)/igfxgl2k.dll $(DISTXP64)/igfxgl32.dll

OGL_HDRS := drivers/opengl_nt4/igfxgl_icd.h \
            drivers/opengl_nt4/igfxgl_funcs.inc \
            drivers/opengl_nt4/igfxgl_math.h \
            drivers/opengl_nt4/igfxgl_rast.h

# ---- Windows NT 4.0 (32-bit x86) -------------------------------------------

OGL_BUILD := $(BUILDNT4)/opengl

CFLAGS_OGL_NT4 := -O2 -mtune=generic -fomit-frame-pointer -Wall -Wextra -Wno-unused-parameter -fno-builtin \
                  -ffreestanding -fno-stack-protector -mno-stack-arg-probe \
                  -fno-asynchronous-unwind-tables -march=i586 -D_X86_=1 -DWINNT4 \
                  -Idrivers/opengl_nt4

CFLAGS_OGL_MMX   := $(CFLAGS_OGL_NT4) -mmmx -mno-sse -mno-sse2
CFLAGS_OGL_SSE2  := $(CFLAGS_OGL_NT4) -msse2 -mfpmath=sse -mstackrealign -mincoming-stack-boundary=2
CFLAGS_OGL_SSE41 := $(CFLAGS_OGL_NT4) -msse4.1 -mfpmath=sse -mstackrealign -mincoming-stack-boundary=2
CFLAGS_OGL_AVX2  := $(CFLAGS_OGL_NT4) -mavx2 -mfma -mfpmath=sse -mstackrealign -mincoming-stack-boundary=2

LDFLAGS_OGL_NT4 := -nostdlib -shared -Wl,--subsystem,windows:4.0 \
                   -Wl,--entry,_DllMainCRTStartup@12 -Wl,--image-base,0x61000000 \
                   -Wl,--file-alignment,0x200 -Wl,--section-alignment,0x1000 \
                   -Wl,--strip-debug

OGL_OBJS := $(OGL_BUILD)/igfxgl_icd.o \
            $(OGL_BUILD)/igfxgl_state.o \
            $(OGL_BUILD)/igfxgl_rast.o \
            $(OGL_BUILD)/igfxgl_mmx.o \
            $(OGL_BUILD)/igfxgl_sse2.o \
            $(OGL_BUILD)/igfxgl_sse41.o \
            $(OGL_BUILD)/igfxgl_avx2.o \
            $(OGL_BUILD)/igfxgl_mt.o

$(OGL_BUILD)/igfxgl_icd.o: drivers/opengl_nt4/igfxgl_icd.c $(OGL_HDRS) | dirsnt4
	@mkdir -p $(OGL_BUILD)
	$(CC) $(CFLAGS_OGL_NT4) -c $< -o $@

$(OGL_BUILD)/igfxgl_state.o: drivers/opengl_nt4/igfxgl_state.c $(OGL_HDRS) | dirsnt4
	@mkdir -p $(OGL_BUILD)
	$(CC) $(CFLAGS_OGL_NT4) -c $< -o $@

$(OGL_BUILD)/igfxgl_rast.o: drivers/opengl_nt4/igfxgl_rast.c $(OGL_HDRS) drivers/opengl_nt4/igfxgl_pre_setup.inc | dirsnt4
	@mkdir -p $(OGL_BUILD)
	$(CC) $(CFLAGS_OGL_NT4) -c $< -o $@

$(OGL_BUILD)/igfxgl_mmx.o: drivers/opengl_nt4/igfxgl_mmx.c $(OGL_HDRS) | dirsnt4
	@mkdir -p $(OGL_BUILD)
	$(CC) $(CFLAGS_OGL_MMX) -c $< -o $@

$(OGL_BUILD)/igfxgl_sse2.o: drivers/opengl_nt4/igfxgl_sse2.c $(OGL_HDRS) drivers/opengl_nt4/igfxgl_pre_setup.inc | dirsnt4
	@mkdir -p $(OGL_BUILD)
	$(CC) $(CFLAGS_OGL_SSE2) -c $< -o $@

$(OGL_BUILD)/igfxgl_sse41.o: drivers/opengl_nt4/igfxgl_sse41.c $(OGL_HDRS) | dirsnt4
	@mkdir -p $(OGL_BUILD)
	$(CC) $(CFLAGS_OGL_SSE41) -c $< -o $@

$(OGL_BUILD)/igfxgl_avx2.o: drivers/opengl_nt4/igfxgl_avx2.c $(OGL_HDRS) | dirsnt4
	@mkdir -p $(OGL_BUILD)
	$(CC) $(CFLAGS_OGL_AVX2) -c $< -o $@

$(OGL_BUILD)/igfxgl_mt.o: drivers/opengl_nt4/igfxgl_mt.c $(OGL_HDRS) | dirsnt4
	@mkdir -p $(OGL_BUILD)
	$(CC) $(CFLAGS_OGL_NT4) -c $< -o $@

$(DISTNT4)/igfxglnt4.dll: drivers/opengl_nt4/igfxglnt4.def $(OGL_OBJS) $(CRT_OBJ) tools/pe_fixup.py | dirsnt4
	$(CC) $(LDFLAGS_OGL_NT4) drivers/opengl_nt4/igfxglnt4.def $(OGL_OBJS) $(CRT_OBJ) -lkernel32 -lgdi32 -luser32 -o $@
	$(PYTHON) tools/pe_fixup.py --dll $@

# ---- Windows 2000 SP4 / XP (32-bit x86, native OS FXSAVE/FXRSTOR) ----------

OGL_BUILD2K := $(BUILD2K)/opengl

CFLAGS_OGL_2K := -O2 -mtune=generic -fomit-frame-pointer -Wall -Wextra -Wno-unused-parameter -fno-builtin \
                 -ffreestanding -fno-stack-protector -mno-stack-arg-probe \
                 -fno-asynchronous-unwind-tables -march=i586 -D_X86_=1 -DWIN2K \
                 -Idrivers/opengl_nt4

CFLAGS_OGL_2K_MMX   := $(CFLAGS_OGL_2K) -mmmx -mno-sse -mno-sse2
CFLAGS_OGL_2K_SSE2  := $(CFLAGS_OGL_2K) -msse2 -mfpmath=sse -mstackrealign -mincoming-stack-boundary=2
CFLAGS_OGL_2K_SSE41 := $(CFLAGS_OGL_2K) -msse4.1 -mfpmath=sse -mstackrealign -mincoming-stack-boundary=2
CFLAGS_OGL_2K_AVX2  := $(CFLAGS_OGL_2K) -mavx2 -mfma -mfpmath=sse -mstackrealign -mincoming-stack-boundary=2

LDFLAGS_OGL_2K := -nostdlib -shared -Wl,--subsystem,windows:5.0 \
                  -Wl,--entry,_DllMainCRTStartup@12 -Wl,--image-base,0x61000000 \
                  -Wl,--file-alignment,0x200 -Wl,--section-alignment,0x1000 \
                  -Wl,--strip-debug

OGL_OBJS2K := $(OGL_BUILD2K)/igfxgl_icd.o \
              $(OGL_BUILD2K)/igfxgl_state.o \
              $(OGL_BUILD2K)/igfxgl_rast.o \
              $(OGL_BUILD2K)/igfxgl_mmx.o \
              $(OGL_BUILD2K)/igfxgl_sse2.o \
              $(OGL_BUILD2K)/igfxgl_sse41.o \
              $(OGL_BUILD2K)/igfxgl_avx2.o \
              $(OGL_BUILD2K)/igfxgl_mt.o

$(OGL_BUILD2K)/igfxgl_icd.o: drivers/opengl_nt4/igfxgl_icd.c $(OGL_HDRS) | dirs2k
	@mkdir -p $(OGL_BUILD2K)
	$(CC) $(CFLAGS_OGL_2K) -c $< -o $@

$(OGL_BUILD2K)/igfxgl_state.o: drivers/opengl_nt4/igfxgl_state.c $(OGL_HDRS) | dirs2k
	@mkdir -p $(OGL_BUILD2K)
	$(CC) $(CFLAGS_OGL_2K) -c $< -o $@

$(OGL_BUILD2K)/igfxgl_rast.o: drivers/opengl_nt4/igfxgl_rast.c $(OGL_HDRS) drivers/opengl_nt4/igfxgl_pre_setup.inc | dirs2k
	@mkdir -p $(OGL_BUILD2K)
	$(CC) $(CFLAGS_OGL_2K) -c $< -o $@

$(OGL_BUILD2K)/igfxgl_mmx.o: drivers/opengl_nt4/igfxgl_mmx.c $(OGL_HDRS) | dirs2k
	@mkdir -p $(OGL_BUILD2K)
	$(CC) $(CFLAGS_OGL_2K_MMX) -c $< -o $@

$(OGL_BUILD2K)/igfxgl_sse2.o: drivers/opengl_nt4/igfxgl_sse2.c $(OGL_HDRS) drivers/opengl_nt4/igfxgl_pre_setup.inc | dirs2k
	@mkdir -p $(OGL_BUILD2K)
	$(CC) $(CFLAGS_OGL_2K_SSE2) -c $< -o $@

$(OGL_BUILD2K)/igfxgl_sse41.o: drivers/opengl_nt4/igfxgl_sse41.c $(OGL_HDRS) | dirs2k
	@mkdir -p $(OGL_BUILD2K)
	$(CC) $(CFLAGS_OGL_2K_SSE41) -c $< -o $@

$(OGL_BUILD2K)/igfxgl_avx2.o: drivers/opengl_nt4/igfxgl_avx2.c $(OGL_HDRS) | dirs2k
	@mkdir -p $(OGL_BUILD2K)
	$(CC) $(CFLAGS_OGL_2K_AVX2) -c $< -o $@

$(OGL_BUILD2K)/igfxgl_mt.o: drivers/opengl_nt4/igfxgl_mt.c $(OGL_HDRS) | dirs2k
	@mkdir -p $(OGL_BUILD2K)
	$(CC) $(CFLAGS_OGL_2K) -c $< -o $@

$(DIST2K)/igfxgl2k.dll: drivers/opengl_nt4/igfxgl2k.def $(OGL_OBJS2K) $(CRT_OBJ) tools/pe_fixup.py | dirs2k
	$(CC) $(LDFLAGS_OGL_2K) drivers/opengl_nt4/igfxgl2k.def $(OGL_OBJS2K) $(CRT_OBJ) -lkernel32 -lgdi32 -luser32 -o $@
	$(PYTHON) tools/pe_fixup.py --win2k --dll $@

# ---- Windows XP x64 (64-bit AMD64 + 32-bit WOW64 companion) ----------------

OGL_BUILDXP64 := $(BUILDXP64)/opengl

CFLAGS_OGL_XP64 := -O2 -mtune=generic -fomit-frame-pointer -Wall -Wextra -Wno-unused-parameter -fno-builtin \
                   -ffreestanding -fno-stack-protector -mno-stack-arg-probe -mno-red-zone \
                   -D_AMD64_=1 -D_WIN64 -DWIN2K -DWINXP64 \
                   -Idrivers/opengl_nt4

CFLAGS_OGL_XP64_MMX   := $(CFLAGS_OGL_XP64) -mmmx -msse2
CFLAGS_OGL_XP64_SSE2  := $(CFLAGS_OGL_XP64) -msse2 -mfpmath=sse
CFLAGS_OGL_XP64_SSE41 := $(CFLAGS_OGL_XP64) -msse4.1 -mfpmath=sse
CFLAGS_OGL_XP64_AVX2  := $(CFLAGS_OGL_XP64) -mavx2 -mfma -mfpmath=sse

LDFLAGS_OGL_XP64 := -nostdlib -shared -Wl,--subsystem,windows:5.2 \
                    -Wl,--entry,DllMainCRTStartup -Wl,--image-base,0x61000000 \
                    -Wl,--file-alignment,0x200 -Wl,--section-alignment,0x1000 \
                    -Wl,--strip-debug

OGL_OBJSXP64 := $(OGL_BUILDXP64)/igfxgl_icd.o \
                $(OGL_BUILDXP64)/igfxgl_state.o \
                $(OGL_BUILDXP64)/igfxgl_rast.o \
                $(OGL_BUILDXP64)/igfxgl_mmx.o \
                $(OGL_BUILDXP64)/igfxgl_sse2.o \
                $(OGL_BUILDXP64)/igfxgl_sse41.o \
                $(OGL_BUILDXP64)/igfxgl_avx2.o \
                $(OGL_BUILDXP64)/igfxgl_mt.o

$(OGL_BUILDXP64)/igfxgl_icd.o: drivers/opengl_nt4/igfxgl_icd.c $(OGL_HDRS) | dirsxp64
	@mkdir -p $(OGL_BUILDXP64)
	$(CC64) $(CFLAGS_OGL_XP64) -c $< -o $@

$(OGL_BUILDXP64)/igfxgl_state.o: drivers/opengl_nt4/igfxgl_state.c $(OGL_HDRS) | dirsxp64
	@mkdir -p $(OGL_BUILDXP64)
	$(CC64) $(CFLAGS_OGL_XP64) -c $< -o $@

$(OGL_BUILDXP64)/igfxgl_rast.o: drivers/opengl_nt4/igfxgl_rast.c $(OGL_HDRS) drivers/opengl_nt4/igfxgl_pre_setup.inc | dirsxp64
	@mkdir -p $(OGL_BUILDXP64)
	$(CC64) $(CFLAGS_OGL_XP64) -c $< -o $@

$(OGL_BUILDXP64)/igfxgl_mmx.o: drivers/opengl_nt4/igfxgl_mmx.c $(OGL_HDRS) | dirsxp64
	@mkdir -p $(OGL_BUILDXP64)
	$(CC64) $(CFLAGS_OGL_XP64_MMX) -c $< -o $@

$(OGL_BUILDXP64)/igfxgl_sse2.o: drivers/opengl_nt4/igfxgl_sse2.c $(OGL_HDRS) drivers/opengl_nt4/igfxgl_pre_setup.inc | dirsxp64
	@mkdir -p $(OGL_BUILDXP64)
	$(CC64) $(CFLAGS_OGL_XP64_SSE2) -c $< -o $@

$(OGL_BUILDXP64)/igfxgl_sse41.o: drivers/opengl_nt4/igfxgl_sse41.c $(OGL_HDRS) | dirsxp64
	@mkdir -p $(OGL_BUILDXP64)
	$(CC64) $(CFLAGS_OGL_XP64_SSE41) -c $< -o $@

$(OGL_BUILDXP64)/igfxgl_avx2.o: drivers/opengl_nt4/igfxgl_avx2.c $(OGL_HDRS) | dirsxp64
	@mkdir -p $(OGL_BUILDXP64)
	$(CC64) $(CFLAGS_OGL_XP64_AVX2) -c $< -o $@

$(OGL_BUILDXP64)/igfxgl_mt.o: drivers/opengl_nt4/igfxgl_mt.c $(OGL_HDRS) | dirsxp64
	@mkdir -p $(OGL_BUILDXP64)
	$(CC64) $(CFLAGS_OGL_XP64) -c $< -o $@

$(DISTXP64)/igfxgl2k.dll: drivers/opengl_nt4/igfxgl2k64.def $(OGL_OBJSXP64) $(CRT_OBJ_XP64) tools/pe_fixup.py | dirsxp64
	$(CC64) $(LDFLAGS_OGL_XP64) drivers/opengl_nt4/igfxgl2k64.def $(OGL_OBJSXP64) $(CRT_OBJ_XP64) -lkernel32 -lgdi32 -luser32 -o $@
	$(PYTHON) tools/pe_fixup.py --winxp64 --dll $@

$(DISTXP64)/igfxgl32.dll: $(DIST2K)/igfxgl2k.dll | dirsxp64
	cp $< $@

# ---- Windows 98 / 98SE (32-bit x86, Ring-0 CR4.OSFXSR verified SSE2 + MMX) --

OGL_BUILD98 := $(BUILD)/opengl

CFLAGS_OGL_98 := -O2 -mtune=generic -fomit-frame-pointer -Wall -Wextra -Wno-unused-parameter -fno-builtin \
                 -ffreestanding -fno-stack-protector -mno-stack-arg-probe \
                 -fno-asynchronous-unwind-tables -march=i586 -D_X86_=1 -DWIN98 \
                 -Idrivers/opengl_nt4 -Idrivers/display_igfx

CFLAGS_OGL_98_MMX   := $(CFLAGS_OGL_98) -mmmx -mno-sse -mno-sse2
CFLAGS_OGL_98_SSE2  := $(CFLAGS_OGL_98) -msse2 -mfpmath=sse -mstackrealign -mincoming-stack-boundary=2
CFLAGS_OGL_98_SSE41 := $(CFLAGS_OGL_98) -msse4.1 -mfpmath=sse -mstackrealign -mincoming-stack-boundary=2
CFLAGS_OGL_98_AVX2  := $(CFLAGS_OGL_98) -mavx2 -mfma -mfpmath=sse -mstackrealign -mincoming-stack-boundary=2

LDFLAGS_OGL_98 := -nostdlib -shared -Wl,--subsystem,windows:4.0 \
                  -Wl,--entry,_DllMainCRTStartup@12 -Wl,--image-base,0x61000000 \
                  -Wl,--file-alignment,0x200 -Wl,--section-alignment,0x1000 \
                  -Wl,--strip-debug

OGL_OBJS98 := $(OGL_BUILD98)/igfxgl_icd.o \
              $(OGL_BUILD98)/igfxgl_state.o \
              $(OGL_BUILD98)/igfxgl_rast.o \
              $(OGL_BUILD98)/igfxgl_mmx.o \
              $(OGL_BUILD98)/igfxgl_sse2.o \
              $(OGL_BUILD98)/igfxgl_sse41.o \
              $(OGL_BUILD98)/igfxgl_avx2.o \
              $(OGL_BUILD98)/igfxgl_mt.o

$(OGL_BUILD98)/igfxgl_icd.o: drivers/opengl_nt4/igfxgl_icd.c $(OGL_HDRS) | dirs
	@mkdir -p $(OGL_BUILD98)
	$(CC) $(CFLAGS_OGL_98) -c $< -o $@

$(OGL_BUILD98)/igfxgl_state.o: drivers/opengl_nt4/igfxgl_state.c $(OGL_HDRS) | dirs
	@mkdir -p $(OGL_BUILD98)
	$(CC) $(CFLAGS_OGL_98) -c $< -o $@

$(OGL_BUILD98)/igfxgl_rast.o: drivers/opengl_nt4/igfxgl_rast.c $(OGL_HDRS) drivers/opengl_nt4/igfxgl_pre_setup.inc | dirs
	@mkdir -p $(OGL_BUILD98)
	$(CC) $(CFLAGS_OGL_98) -c $< -o $@

$(OGL_BUILD98)/igfxgl_mmx.o: drivers/opengl_nt4/igfxgl_mmx.c $(OGL_HDRS) | dirs
	@mkdir -p $(OGL_BUILD98)
	$(CC) $(CFLAGS_OGL_98_MMX) -c $< -o $@

$(OGL_BUILD98)/igfxgl_sse2.o: drivers/opengl_nt4/igfxgl_sse2.c $(OGL_HDRS) drivers/opengl_nt4/igfxgl_pre_setup.inc | dirs
	@mkdir -p $(OGL_BUILD98)
	$(CC) $(CFLAGS_OGL_98_SSE2) -c $< -o $@

$(OGL_BUILD98)/igfxgl_sse41.o: drivers/opengl_nt4/igfxgl_sse41.c $(OGL_HDRS) | dirs
	@mkdir -p $(OGL_BUILD98)
	$(CC) $(CFLAGS_OGL_98_SSE41) -c $< -o $@

$(OGL_BUILD98)/igfxgl_avx2.o: drivers/opengl_nt4/igfxgl_avx2.c $(OGL_HDRS) | dirs
	@mkdir -p $(OGL_BUILD98)
	$(CC) $(CFLAGS_OGL_98_AVX2) -c $< -o $@

$(OGL_BUILD98)/igfxgl_mt.o: drivers/opengl_nt4/igfxgl_mt.c $(OGL_HDRS) | dirs
	@mkdir -p $(OGL_BUILD98)
	$(CC) $(CFLAGS_OGL_98) -c $< -o $@

$(DIST)/igfxgl98.dll: drivers/opengl_nt4/igfxgl98.def $(OGL_OBJS98) $(CRT_OBJ) tools/pe_fixup.py | dirs
	$(CC) $(LDFLAGS_OGL_98) drivers/opengl_nt4/igfxgl98.def $(OGL_OBJS98) $(CRT_OBJ) -lkernel32 -lgdi32 -luser32 -o $@
	$(PYTHON) tools/pe_fixup.py --dll $@
