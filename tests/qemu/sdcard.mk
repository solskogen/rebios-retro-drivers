# tests/qemu/sdcard.mk - QEMU bare-metal SDHCI + SD Card (SDHC) test configuration

TEST_sdcard_SRCS := ../../common/hwcore/sdhci_core.c
TEST_sdcard_QEMU := -drive id=sd0,if=none,format=raw,file=build/sd_test.img,snapshot=on \
                    -device sdhci-pci,sd-spec-version=3 \
                    -device sd-card,drive=sd0

build/sd_test.img:
	@mkdir -p build
	@python3 -c 'import struct, sys; mk=lambda s: struct.pack("<II",0x53444843,s)+bytes((((s*31)^(i*11)^0x3C)&0xFF) for i in range(8,512)); f=open(sys.argv[1],"wb"); f.truncate(64*1024*1024); f.seek(0); [f.write(mk(s)) for s in range(64)]; f.close()' $@

run-sdcard: build/sd_test.img
