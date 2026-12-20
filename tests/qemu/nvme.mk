# tests/qemu/nvme.mk - QEMU bare-metal NVMe 1.4 test configuration

TEST_nvme_SRCS := ../../common/hwcore/nvme_core.c
TEST_nvme_QEMU := -drive id=nv0,if=none,format=raw,file=build/nvme_test.img,snapshot=on \
                  -device nvme,drive=nv0,serial=X2LNVME0

build/nvme_test.img:
	@mkdir -p build
	@python3 -c 'import struct, sys; mk=lambda s: struct.pack("<II",0x4E564D45,s)+bytes((((s*41)^(i*17)^0x5A)&0xFF) for i in range(8,512)); f=open(sys.argv[1],"wb"); f.truncate(3*1024*1024*1024); f.seek(0); [f.write(mk(s)) for s in range(128)]; f.seek(5000000*512); [f.write(mk(5000000+s)) for s in range(8)]; f.close()' $@

run-nvme: build/nvme_test.img
