# SPDX-License-Identifier: GPL-3.0-or-later
# Standalone GPL-3.0 bare-metal 4-CPU SMP QEMU test for drivers/cpu_simd/
# Links zero files and includes zero headers from common/hwcore/.

TEST_winsimd_QEMU := -cpu max -smp 4

WINSIMD_QEMU_CFLAGS := $(filter-out -I../../common/hwcore,$(CFLAGS)) \
                       -DWINSIMD_QEMU=1 -I../../drivers/cpu_simd

build/winsimd.elf: test_winsimd.c boot.S libk.c libk.h linker.ld winsimd.mk \
                   ../../drivers/cpu_simd/core.c \
                   ../../drivers/cpu_simd/ctxguard.c \
                   ../../drivers/cpu_simd/winsimd_x86.S \
                   ../../drivers/cpu_simd/ilf.h \
                   ../../drivers/cpu_simd/ctxguard.h \
                   ../../drivers/cpu_simd/lowlevel.h
	@mkdir -p build
	$(CC) $(WINSIMD_QEMU_CFLAGS) $(LDFLAGS) -o $@ \
	      boot.S libk.c \
	      ../../drivers/cpu_simd/core.c \
	      ../../drivers/cpu_simd/ctxguard.c \
	      ../../drivers/cpu_simd/winsimd_x86.S \
	      test_winsimd.c
