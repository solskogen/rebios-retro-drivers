# tests/qemu/hda_hdmi_glk.mk - Mock HDA controller + Radxa X2L ALC269VC + Gemini Lake HDMI (0x8086280D)
TEST_hda_hdmi_glk_SRCS   := ../../common/hwcore/hda_core.c
TEST_hda_hdmi_glk_CFLAGS := -DOSAL_MOCK_MMIO
TEST_hda_hdmi_glk_QEMU   :=
