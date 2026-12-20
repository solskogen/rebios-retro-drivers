# tests/qemu/ahci.mk - QEMU Q35 ICH9 SATA AHCI bare-metal test configuration

TEST_ahci_SRCS := ../../common/hwcore/ahci_core.c
TEST_ahci_QEMU := -drive id=sata0,if=none,format=raw,file=build/ahci_test.img,snapshot=on \
                  -device ide-hd,drive=sata0,bus=ide.0

build/ahci_test.img:
	@mkdir -p build
	@python3 -c 'import struct, sys; mk=lambda s: struct.pack("<II",0x41484349,s)+bytes((((s*29)^(i*19)^0xC3)&0xFF) for i in range(8,512)); f=open(sys.argv[1],"wb"); f.truncate(3*1024*1024*1024); f.seek(0); [f.write(mk(s)) for s in range(64)]; f.seek(5000000*512); [f.write(mk(5000000+s)) for s in range(8)]; f.close()' $@

run-ahci: build/ahci_test.img
