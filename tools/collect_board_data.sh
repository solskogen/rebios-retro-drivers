#!/bin/bash
# collect_board_data.sh - gather the hardware facts needed to add a new board to
# rebios-retro-drivers. Run as root on a recent Linux distribution (kernel 6.x,
# a live USB is fine) on the target board, ideally booted via its normal UEFI
# firmware. See DEVELOPMENT.md ("Adding Support for a New Board").
#
# Everything is best effort: a missing tool only skips that file. The result is
# a directory plus a .tar.gz to attach to an issue / send to the maintainers.
#
#   sudo ./tools/collect_board_data.sh [output-dir]
#
# Useful packages: pciutils usbutils dmidecode acpica-tools (acpidump, iasl)
# msr-tools intel-gpu-tools alsa-utils nvme-cli ethtool gpiod hdparm smartmontools

OUT="${1:-board-data-$(hostname 2>/dev/null || echo board)-$(date +%Y%m%d)}"
mkdir -p "$OUT"/{pci,acpi,cpu,gpu,audio,storage,usb,net,platform,system}

have() { command -v "$1" >/dev/null 2>&1; }
run()  { local f="$1"; shift; if have "$1"; then "$@" >"$OUT/$f" 2>&1; fi; }
cp_()  { [ -e "$1" ] && cp -r "$1" "$OUT/$2" 2>/dev/null; }

# ---- System / firmware -------------------------------------------------------
uname -a                      >"$OUT/system/uname.txt" 2>&1
cat /etc/os-release           >"$OUT/system/os-release.txt" 2>&1
cat /proc/cmdline             >"$OUT/system/cmdline.txt" 2>&1
dmesg                         >"$OUT/system/dmesg.txt" 2>&1
run system/dmidecode.txt dmidecode
run system/efibootmgr.txt efibootmgr -v
[ -d /sys/firmware/efi ] && echo "booted via UEFI" >"$OUT/system/boot-mode.txt" || echo "booted via legacy BIOS" >"$OUT/system/boot-mode.txt"
cat /proc/iomem               >"$OUT/system/iomem.txt" 2>&1
cat /proc/ioports             >"$OUT/system/ioports.txt" 2>&1
cat /proc/interrupts          >"$OUT/system/interrupts.txt" 2>&1
cat /proc/meminfo             >"$OUT/system/meminfo.txt" 2>&1

# ---- PCI: topology, IDs, routing, and raw config space -------------------------
lspci -nnvvv                  >"$OUT/pci/lspci-nnvvv.txt" 2>&1
lspci -tvnn                   >"$OUT/pci/lspci-tree.txt" 2>&1
lspci -nn -xxxx               >"$OUT/pci/lspci-config-full.txt" 2>&1
for d in /sys/bus/pci/devices/*; do
  n=$(basename "$d")
  {
    echo "== $n =="
    for a in vendor device subsystem_vendor subsystem_device class revision irq \
             enable msi_bus driver_override; do
      [ -r "$d/$a" ] && echo "$a: $(cat "$d/$a" 2>/dev/null)"
    done
    [ -L "$d/driver" ] && echo "driver: $(basename "$(readlink "$d/driver")")"
    echo "resource:"; cat "$d/resource" 2>/dev/null
  } >>"$OUT/pci/sysfs-devices.txt"
done

# ---- ACPI: raw tables plus disassembly ----------------------------------------
if have acpidump; then
  ( cd "$OUT/acpi" && acpidump -b >/dev/null 2>&1 )
  if have iasl; then ( cd "$OUT/acpi" && iasl -e *.dat -d *.dat >/dev/null 2>&1 ); fi
fi
cp_ /sys/firmware/acpi/tables acpi/sysfs-tables
for d in /sys/bus/acpi/devices/*; do
  [ -r "$d/hid" ] && echo "$(basename "$d") hid=$(cat "$d/hid") path=$(cat "$d/path" 2>/dev/null) status=$(cat "$d/status" 2>/dev/null)"
done >"$OUT/acpi/acpi-devices.txt" 2>&1

# ---- CPU / MSRs / MTRR ----------------------------------------------------------
lscpu                         >"$OUT/cpu/lscpu.txt" 2>&1
cat /proc/cpuinfo             >"$OUT/cpu/cpuinfo.txt" 2>&1
cat /proc/mtrr                >"$OUT/cpu/proc-mtrr.txt" 2>&1
if have rdmsr; then
  modprobe msr 2>/dev/null
  for m in 0xce 0xfe 0x1a0 0x1ad 0x277 0x2ff 0x770 0x771 0x774 \
           0x200 0x201 0x202 0x203 0x204 0x205 0x206 0x207 \
           0x208 0x209 0x20a 0x20b 0x20c 0x20d 0x20e 0x20f; do
    echo "msr $m: $(rdmsr -p 0 $m 2>&1)"
  done >"$OUT/cpu/msr.txt"
fi

# ---- Graphics: what GOP/VBE hands over, display engine state --------------------
for c in /sys/class/drm/card*-*; do
  [ -e "$c/status" ] || continue
  {
    echo "== $(basename "$c") status=$(cat "$c/status") enabled=$(cat "$c/enabled" 2>/dev/null)"
    cat "$c/modes" 2>/dev/null | head -20
  } >>"$OUT/gpu/connectors.txt"
  [ -r "$c/edid" ] && cp "$c/edid" "$OUT/gpu/$(basename "$c").edid"
done
mount -t debugfs none /sys/kernel/debug 2>/dev/null
cp_ /sys/kernel/debug/dri/0/i915_display_info gpu/i915_display_info.txt
cp_ /sys/kernel/debug/dri/0/i915_power_domain_info gpu/i915_power_domain_info.txt
cp_ /sys/kernel/debug/dri/0/i915_dmc_info gpu/i915_dmc_info.txt
run gpu/intel_audio_dump.txt intel_audio_dump
if have intel_reg; then
  # power wells, DC states, audio pin/clock config, per-transcoder DDI and timing
  regs="0x45400 0x45404 0x45504 0x48414 0x65900 0x65ef0 0x650c0 0x65f10"
  for p in 0 1 2 3; do
    regs="$regs $(printf '0x%x 0x%x 0x%x 0x%x' $((0x65000+p*0x100)) $((0x65010+p*0x100)) \
                  $((0x65028+p*0x100)) $((0x60400+p*0x1000)))"
    regs="$regs $(printf '0x%x' $((0x60000+p*0x1000)))"
  done
  for r in $regs; do echo "$r: $(intel_reg read "$r" 2>&1)"; done >"$OUT/gpu/intel_reg.txt"
fi

# ---- Audio: codec graph, jack/ELD data, mixer layout ----------------------------
cat /proc/asound/cards        >"$OUT/audio/cards.txt" 2>&1
for f in /proc/asound/card*/codec#* /proc/asound/card*/eld#* /proc/asound/card*/pcm*/info; do
  [ -r "$f" ] && { echo "== $f =="; cat "$f"; } >>"$OUT/audio/proc-asound.txt" 2>&1
done
run audio/amixer.txt amixer -c 0 contents
run audio/aplay-l.txt aplay -l
run audio/arecord-l.txt arecord -l
have alsa-info.sh && alsa-info.sh --no-upload --stdout >"$OUT/audio/alsa-info.txt" 2>&1

# ---- Storage / USB / network / platform buses ----------------------------------
lsblk -O                      >"$OUT/storage/lsblk.txt" 2>&1
run storage/nvme-list.txt nvme list
for n in /dev/nvme[0-9]; do [ -e "$n" ] && nvme id-ctrl "$n" -H >>"$OUT/storage/nvme-id-ctrl.txt" 2>&1; done
for s in /dev/sd?; do [ -e "$s" ] && hdparm -I "$s" >>"$OUT/storage/hdparm.txt" 2>&1; done
for m in /sys/kernel/debug/mmc*; do
  [ -d "$m" ] && { echo "== $m =="; cat "$m/ios" "$m/caps" "$m/caps2" 2>/dev/null; } >>"$OUT/storage/mmc-debugfs.txt"
done
grep -iE "mmc|sdhci|nvme|ahci|ata[0-9]" "$OUT/system/dmesg.txt" >"$OUT/storage/dmesg-storage.txt" 2>&1
run usb/lsusb-tv.txt lsusb -tv
run usb/lsusb-v.txt lsusb -v
for i in /sys/class/net/*; do
  n=$(basename "$i"); [ "$n" = lo ] && continue
  { echo "== $n =="; ethtool -i "$n"; ethtool "$n"; ethtool -d "$n"; } >>"$OUT/net/ethtool.txt" 2>&1
done
run platform/gpioinfo.txt gpioinfo
cp_ /sys/kernel/debug/pinctrl platform/pinctrl
ls /sys/bus/platform/devices   >"$OUT/platform/platform-devices.txt" 2>&1
ls -R /sys/class/intel_pmt     >"$OUT/platform/intel_pmt.txt" 2>&1
ls /sys/bus/i2c/devices /sys/bus/spi/devices >"$OUT/platform/i2c-spi.txt" 2>&1
run platform/i2cdetect.txt i2cdetect -l
cat /sys/devices/system/cpu/intel_pstate/status >"$OUT/platform/intel_pstate.txt" 2>&1

tar -czf "$OUT.tar.gz" "$OUT" 2>/dev/null
echo "Wrote $OUT and $OUT.tar.gz"
echo "Also note by hand: UEFI settings (HPET, Above-4G decoding, VT-x, Secure Boot) and board photos."
