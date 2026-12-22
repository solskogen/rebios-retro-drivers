# Radxa X2L Retro Drivers (Windows 98 SE, Windows 2000 SP4, Windows XP x86 & XP x64)

Single-file driver packs for the **Radxa X2L** (Intel Celeron J4125 / Gemini Lake Refresh) running under **stock ReBIOS**:

- **Windows 98 / 98SE:** `dist/win98/x2l98.exe`
- **Windows 2000 SP4 & Windows XP (32-bit, SP2/SP3):** `dist/win2k/x2l2k.exe`
- **Windows XP Professional x64 Edition (NT 5.2, AMD64):** `dist/winxp64/x2lxp64.exe`

> **Real-hardware status (Radxa X2L under stock ReBIOS, UEFI HPET = Disabled):**
> - **Windows XP x64 (NT 5.2, AMD64):** **Verified working** — NVMe boot (`nvme2k.sys`), clean reboots with USB storage attached (`usbsto2k.sys`), crisp HDMI audio (`hda2k.sys`), display, networking, and platform drivers all working on real hardware.
> - **Windows 2000 SP4:** NVMe boot, desktop, drivers, and HDMI audio verified on real hardware (shares the `usbsto2k.sys` and `hda2k.sys` fixes).
> - **Windows 98 SE:** **Verified working** on real hardware — NVMe boot (`nvme98.mpd`), SATA AHCI (`ahci98.mpd`), Realtek GbE (`r8168_98.sys`), display (`igfx98` with WC MTRR, 2D WRAM blits, DirectDraw, and Direct3D 7/8/9 HAL), audio, and platform drivers all working with zero Device Manager conflicts.

## Included Drivers

| Device | Hardware ID | Windows 98 SE | Win2k / XP x86 / XP x64 |
|---|---|---|---|
| Intel UHD Graphics 600 (Gemini Lake) | `PCI\VEN_8086&DEV_3185` | `igfx98.drv` + `igfx98.vxd` + `vmhal9x.dll` (WC MTRR + DDraw 2D HAL + SW D3D 7/8/9 HAL) | `igfx2k.sys` + `igfx2kd.dll` (WC MTRR + DDraw 2D HAL + SW D3D 7/8/9 HAL) |
| NVMe SSD (Intel 600p & generic) | `PCI\VEN_8086&DEV_F1A5`, `PCI\CC_010802` | `nvme98.mpd` | `nvme2k.sys` (`Start=0` boot-capable, strictly ordered QD=1, 32-bit DMA) |
| Intel Gemini Lake SATA AHCI | `PCI\VEN_8086&DEV_31E3`, `PCI\CC_010601` | `ahci98.mpd` | `ahci2k.sys` (`Start=0` boot-capable) |
| Intel Gemini Lake eMMC & SD Card | `PCI\VEN_8086&DEV_31CC` (eMMC), `31CA` (SD) | `emmc98.mpd` | `emmc2k.sys` (`Start=0` boot-capable) |
| Intel Gemini Lake USB 3.0 xHCI | `PCI\VEN_8086&DEV_31A8` | `xhci98.sys` | `xhci2k.sys` (`Start=0` USB boot) |
| USB Mass Storage (`08/06/50`) | `LPUSBSTOR\BOT` / `USB\Class_08&SubClass_06&Prot_50` | `usbsto98.sys` + `usbmsc98.pdr` | `usbsto2k.sys` (`Start=0` USB boot) |
| USB Hubs, Billboard & HID | `05E3:0608`, `0BDA:5411/5412/5418`, `USB\Class_09` | `x2l_usb_periph.inf` + inbox `INPUT.INF` | `x2l_usb_periph2k.inf` + inbox `HidUsb` |
| Intel HD Audio + ALC269VC + GLK HDMI | `PCI\VEN_8086&DEV_3198` (`SUBSYS_115A10EC`) | `hda98.sys` | `hda2k.sys` (ALC269VC + GLK Display v10 HDMI `8086:280D`) |
| Realtek RTL8111H / RTL8168h GbE | `PCI\VEN_10EC&DEV_8168` (rev 15, XID 541) | `r8168_98.sys` | `r8168_2k.sys` |
| Onboard RP2040 CDC-ACM Serial | `USB\VID_2E8A&PID_0005`, `PID_000A` | `rpcdc98.sys` (`COM5`) | `rpcdc2k.sys` (`COM5`) |
| Intel LPSS I2C 0–7 (8 controllers) | `PCI\VEN_8086&DEV_31AC..31BA` | `i2cdw98.sys` (`\\.\X2LI2C0..7`) | `i2cdw2k.sys` (`\\.\X2LI2C0..7`) |
| Intel LPSS UART 0–3 (4 controllers) | `PCI\VEN_8086&DEV_31BC/31BE/31C0/31EE` | `uartdw98.sys` (`\\.\X2LUART0..3`) | `uartdw2k.sys` (`\\.\X2LUART0..3`) |
| Intel LPSS SPI 0–2 (3 controllers) | `PCI\VEN_8086&DEV_31C2/31C4/31C6` | `spipxa98.sys` (`\\.\X2LSPI0..2`) | `spipxa2k.sys` (`\\.\X2LSPI0..2`) |
| Intel SMBus (`i801`) & TXE/MEI | `8086:31D4`, `8086:319A` | `i801sm98.sys`, `mei98.sys` | `i801sm2k.sys`, `mei2k.sys` |
| Intel Gemini Lake Host Bridge & HWP Turbo | `PCI\VEN_8086&DEV_31F0` | `hwp98.sys` | `hwp2k.sys` (HWP/EIST turbo + telemetry) |
| Intel Gemini Lake GPIO (4 communities) | `ACPI\INT3453` | `gpio98.sys` (`\\.\X2LGPIO0..3`) | `gpio2k.sys` (`\\.\X2LGPIO0..3`) |
| Chipset Bridges, Win98 IRQ Steering & ACPI Stubs | `31D8/31D6/31D7/31E8/31D0`, `INT33A1`, `PNP0103`, `ACPI0007` | `x2l_chipset.inf`, `x2lirq98.pci`, `x2l_acpi.inf`, `x2l_ports.inf` | `x2l_chipset2k.inf`, `x2l_acpi2k.inf` |

## Preparing the Drive & Installing ReBIOS

In UEFI setup on the Radxa X2L:
- Disable **Secure Boot**
- Ensure **Intel VT-x** is enabled
- Disable **High Precision Timer (HPET)** (required for Windows 2000 / XP / XP x64 under stock ReBIOS `v0.16.0` to avoid an `acpi.sys` boot BSOD `STOP 0x1E`/`0x7E`; see [DEVELOPMENT.md](DEVELOPMENT.md))

Use an **MBR (`msdos`)** partition table with two primary partitions:
- **Partition 1 (`0xEF`, 64 MiB FAT32):** EFI System Partition holding stock `rebios.efi` at `/EFI/BOOT/BOOTX64.EFI`.
- **Partition 2 (`0x0C`, bootable, <= 128 GiB):** OS partition (FAT32 for Windows 98 SE; NTFS or FAT32 for Windows 2000 / XP / XP x64).

## How to Install Windows 98 SE

1. Attach the prepared disk (NVMe, USB, or eMMC) to a VM and run Part 1 of `win98-quickinstall` onto Partition 2.
2. Copy `dist/win98/x2l98.exe` onto the disk.
3. Move the disk to the **Radxa X2L** and boot under **stock ReBIOS** to complete Windows 98 SE setup.
4. Once on the desktop, run `x2l98.exe` and reboot (`x2l98.exe` automatically applies `MaxPhysPage=20000` / `MaxFileCache=65536` to `SYSTEM.INI`). Leave **Enable xHCI full USB 3.0 takeover** *unchecked* when booting from USB; check it when booting from internal NVMe/eMMC.

- **CLI flags:** `/S` (`/SILENT`), `/NOREBOOT`, `/NOIGFX`, `/XHCITAKEOVER`, `/NORAMLIMIT`, `/REINSTALL`, `/EXTRACT:<dir>`, `/?` (`/H`).
- **Entering MS-DOS mode when booting from NVMe:** Once `nvme98.mpd` initializes the NVMe controller, it replaces SeaBIOS's real-mode NVMe queues, so a warm **Start → Shut Down → Restart in MS-DOS mode** (which exits protected mode without rebooting through BIOS) will hang or fail to read `COMMAND.COM`. To enter real-mode MS-DOS cleanly:
  - Hold `Ctrl` (or press `F8`) at boot and select **Command prompt only** (or set `BootGUI=0` in `C:\MSDOS.SYS` and launch Windows manually with `win`), **or**
  - Edit `C:\WINDOWS\Exit to Dos.pif` (or any DOS `.pif` shortcut) → **Properties → Program → Advanced → MS-DOS mode → Specify a new MS-DOS configuration** so Windows 98 performs a full reboot through SeaBIOS when switching to/from MS-DOS mode.

## How to Install Windows 2000 SP4 / Windows XP (32-bit) / XP x64

1. Attach the prepared disk to a VM (QEMU/KVM or VirtualBox) and complete **both Part 1 (text mode) and Part 2 (GUI mode)** of Windows 2000 SP4, Windows XP (32-bit), or Windows XP x64 Setup inside the VM.
2. Inside the VM desktop, copy `dist/win2k/x2l2k.exe` (for Win2k / XP x86) or `dist/winxp64/x2lxp64.exe` (for XP x64) onto the disk and run boot-only prep:
   ```cmd
   x2l2k.exe /PREPAREBOOT
   ```
   *(or `x2lxp64.exe /PREPAREBOOT` on XP x64; you can also check **Prepare boot-only storage drivers for Radxa X2L (run inside VM)** and click **Prepare Boot** in the GUI)*. `/PREPAREBOOT` stages **only** the 5 boot-storage drivers & INFs — **NVMe (`nvme2k.sys`), SATA AHCI (`ahci2k.sys`), eMMC/SD (`emmc2k.sys`), and USB xHCI + BOT (`xhci2k.sys` + `usbsto2k.sys`)** — as `Start=0` + `CriticalDeviceDatabase` + `SafeBoot`, without registering non-boot INFs or modifying any VM devices.
3. Shut down the VM, move the disk to the **Radxa X2L** (with **UEFI HPET = Disabled**), and boot under **stock ReBIOS**.
4. On the first boot on real hardware, close/cancel any **Found New Hardware** wizards and run `x2l2k.exe` (or `x2lxp64.exe`) normally (without `/PREPAREBOOT`) to register and install all remaining drivers (chipset, display, HDMI/analog audio, Ethernet, USB peripherals, LPSS I2C/UART/SPI, SMBus, TXE, HWP), then reboot.

- **CLI flags:** `/S` (`/SILENT`), `/NOREBOOT`, `/NOIGFX`, `/XHCITAKEOVER`, `/PREPAREBOOT` (boot-storage only, for VM→HW prep), `/EXTRACT:<dir>`, `/?` (`/H`).

## Building from Source

```bash
make -j4 all       # Build all three packs (win98, win2k, winxp64) and run static checks
make win98         # Build Windows 98 pack only
make win2k         # Build Windows 2000 SP4 / XP x86 pack only
make winxp64       # Build Windows XP x64 pack only
make host-tests    # Run host ASan+UBSan, ABI, FP-safety, and kernel stack-frame tests
make qemu-tests    # Run all 14 bare-metal QEMU hardware-core tests
make analyze       # Run clang-tidy + Clang Static Analyzer across all C sources
```

Requires `i686-w64-mingw32-gcc`, `x86_64-w64-mingw32-gcc`, Open Watcom v2 (`/opt/watcom`), `qemu-system-i386`, and Python 3. See [DEVELOPMENT.md](DEVELOPMENT.md) for technical architecture and verification notes.
