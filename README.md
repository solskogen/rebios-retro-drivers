# ReBIOS Retro Drivers (Windows NT 4.0, Windows 98 / 98SE / Me, Windows 2000 SP4, Windows XP x86 & XP x64)

Combined-source, per-board-target single-file retro driver packs for modern Intel SBCs running under **stock [ReBIOS](https://github.com/ReBIOS-Project/ReBIOS)**. Every shared driver, unified INF, and installer is maintained in one codebase, compiled once per OS, and packaged into **one universal multi-OS installer `.exe` per board** that automatically detects Windows 98 / 98SE / Me, Windows NT 4.0, Windows 2000 SP4 / XP (32-bit), or Windows XP x64 Edition (AMD64):

| Board | SoC | Universal Multi-OS Installer (Win98 / Me / NT4 / Win2k / XP x86 / XP x64) | Unpacked Driver Directories |
|---|---|---|---|
| **Radxa X2L** | Intel Celeron J4125 (Gemini Lake) | `dist/x2l/x2l.exe` | `dist/x2l/{nt4,win98,win2k,winxp64}/` |
| **LattePanda Iota** | Intel N150 (Alder Lake-N) | `dist/lpiota/lpiota.exe` | `dist/lpiota/{nt4,win98,win2k,winxp64}/` |

> **Real-hardware status (stock ReBIOS):**
> - **Radxa X2L (UEFI HPET = Disabled):** Windows 98 SE, Windows 2000 SP4, and Windows XP x64 all verified working on real hardware — NVMe/AHCI/eMMC storage, Realtek GbE, display (WC MTRR + fast 2D WRAM blits + DirectDraw + Direct3D 7/8/9 HAL), HDMI + analog audio, and platform drivers with zero Device Manager conflicts.
> - **LattePanda Iota:** Windows 98 SE, Windows 2000 SP4, and Windows XP x64 packs share the exact same drivers (now including the ~22–26× faster Win98 D3D rasterizer, Win98 D3D 7/8/9 Flip fix, and `WININIT.INI` flush).

## Included Shared Drivers

| Device | Hardware IDs (GLK / ADL-N) | Windows 98 / 98SE / Me | Win2k / XP x86 / XP x64 |
|---|---|---|---|
| CPU SIMD Enabler & Context Guard (`WINSIMD`) | Intel x86 / x86-64 (`SSE..SSE4.2`, `AVX`/`AVX2`) | `winsimd.vxd` + `winsinfo.exe` (enables & guards `XMM`/`YMM` across threads) | `winsimdnt4.sys` (NT 4.0) / `winsimd2k.sys` (Win2k/XP/XP x64) + `winsinfo.exe` |
| Intel Integrated Graphics (VBE/GOP) | `8086:3185` (GLK), `8086:46D4` (ADL-N) | `igfx98.drv` + `igfx98.vxd` + `vmhal9x.dll` + `igfxgl98.dll` (WC MTRR + DDraw 2D HAL + fast SW D3D 7/8/9 HAL + OpenGL ICD) | `igfx2k.sys` + `igfx2kd.dll` + `igfxgl2k.dll` (NT 4.0: `igfxnt4.sys` + `igfxnt4d.dll` + `igfxglnt4.dll`) |
| NVMe SSD (X2L) | `8086:F1A5`, `PCI\CC_010802` | `nvme98.mpd` | `nvme2k.sys` (`Start=0` boot-capable, strictly ordered QD=1, 32-bit DMA) |
| SATA AHCI (X2L) | `8086:31E3`, `PCI\CC_010601` | `ahci98.mpd` | `ahci2k.sys` (`Start=0` boot-capable) |
| Intel SDHCI eMMC & SD Card | `8086:31CC`, `31CA` (GLK), `8086:54C4` (ADL-N) | `emmc98.mpd` | `emmc2k.sys` (`Start=0` boot-capable) |
| Intel USB 3.x xHCI | `8086:31A8` (GLK), `8086:54ED` (ADL-N) | `xhci98.sys` | `xhci2k.sys` (`Start=0` USB boot) |
| USB Mass Storage (`08/06/50`) | `LPUSBSTOR\BOT` / `USB\Class_08&SubClass_06&Prot_50` | `usbsto98.sys` + `usbmsc98.pdr` | `usbsto2k.sys` (`Start=0` USB boot) |
| USB Hubs, Billboard & HID | `05E3:0608`, `0BDA:5411/5412/5418`, `USB\Class_09` | `rebios_usb_periph.inf` + inbox `INPUT.INF` | `rebios_usb_periph2k.inf` + inbox `HidUsb` |
| Intel HD Audio + Realtek ALC269VC + HDMI | `8086:3198` (GLK), `8086:54C8` (ADL-N) | `hda98.sys` | `hda2k.sys` (auto-detects GLK vs Gen12 HDMI audio); NT 4.0: `hdant4.sys` + `hdant4.dll` (see NT 4.0 section) |
| Realtek RTL8111H / RTL8168h PCIe GbE | `PCI\VEN_10EC&DEV_8168` | `r8168_98.sys` | `r8168_2k.sys` |
| Onboard RP2040 CDC-ACM Serial | `USB\VID_2E8A&PID_0005`, `PID_000A` | `rpcdc98.sys` (`COM5`) | `rpcdc2k.sys` (`COM5`) |
| Intel LPSS I2C | `8086:31AC..31BA` (GLK), `8086:54E8` (ADL-N) | `i2cdw98.sys` (`\\.\I2CDW0..7`) | `i2cdw2k.sys` (`\\.\I2CDW0..7`) |
| Intel LPSS UART & SPI (X2L) | `8086:31BC/31BE/31C0/31EE`, `31C2/31C4/31C6` | `uartdw98.sys` (`\\.\LPSSUART0..3`), `spipxa98.sys` (`\\.\LPSSSPI0..2`) | `uartdw2k.sys`, `spipxa2k.sys` |
| Intel PCH SPI Flash (Iota) | `PCI\VEN_8086&DEV_54A4` | `spiint98.sys` (`\\.\INTFLASH0`) | `spiint2k.sys` (`\\.\INTFLASH0`) |
| Intel SMBus (`i801`) & TXE/CSME HECI | `8086:31D4`/`54A3`, `8086:319A`/`54E0` | `i801sm98.sys`, `mei98.sys` | `i801sm2k.sys`, `mei2k.sys` |
| Intel HWP Turbo & PMT/VSEC | `8086:31F0` (X2L), `8086:467D` (Iota) | `hwp98.sys` (X2L), `ipmt98.sys` (`\\.\INTPMT0`, Iota) | `hwp2k.sys` (X2L), `ipmt2k.sys` (Iota) |
| Intel PCH GPIO | `ACPI\INT3453` (GLK), `ACPI\INTC1057` (ADL-N) | `gpio98.sys` (`\\.\INTGPIO0..3`) | `gpio2k.sys` (`\\.\INTGPIO0..3`) |
| Chipset Bridges, IRQ Steering & ACPI Stubs | GLK + ADL-N bridges, `INT33A1`, `INT340E`, `INTC1099`, `PNP0103`, `ACPI0007` | `rebios_chipset.inf`, `x2lirq98.pci` (X2L), `rebios_acpi.inf`, `rebios_ports.inf` | `rebios_chipset2k.inf`, `rebios_acpi2k.inf` |

## Preparing the Drive & Installing ReBIOS

In UEFI setup:
- Disable **Secure Boot**
- Ensure **Intel VT-x** is enabled
- On **Radxa X2L**, disable **High Precision Timer (HPET)** (required for Windows 2000 / XP / XP x64 under stock ReBIOS `v0.16.0` to avoid an `acpi.sys` boot BSOD `STOP 0x1E`/`0x7E`; see [DEVELOPMENT.md](DEVELOPMENT.md))

Use an **MBR (`msdos`)** partition table with two primary partitions:
- **Partition 1 (`0xEF`, 64 MiB FAT32):** EFI System Partition holding stock `rebios.efi` at `/EFI/BOOT/BOOTX64.EFI`.
- **Partition 2 (`0x0C`, bootable, <= 128 GiB):** OS partition (FAT32 for Windows 98 SE / Me; NTFS or FAT32 for Windows 2000 / XP / XP x64).

## How to Install Windows 98 SE / Windows Me

1. Attach the prepared disk (NVMe, USB, or eMMC) to a VM and run Part 1 of [`win98-quickinstall`](https://github.com/oerg866/win98-quickinstall) (or copy Windows Me `\WIN9X` setup files) onto Partition 2.
2. Copy the board's universal installer (`dist/x2l/x2l.exe` or `dist/lpiota/lpiota.exe`) onto the disk. (The extracted directory `dist/<board>/win98/` or `/EXTRACT:<dir>` can also be used directly with `win98-quickinstall`'s `drivers/` folder.)
3. Move the disk to the target board and boot under **stock ReBIOS** to complete Windows 98 SE / Windows Me setup. *(On Radxa X2L, keep HPET disabled in UEFI when running Windows Me in ACPI mode as well.)*
4. Once on the desktop, run `x2l.exe` (or `lpiota.exe`) and reboot (automatically applies `MaxPhysPage=20000` / `MaxFileCache=65536` to `SYSTEM.INI` and 64 KB VFAT `ReadAheadThreshold`). Leave **Enable xHCI full USB 3.x takeover** *unchecked* when booting from USB; check it when booting from internal NVMe/eMMC.

- **CLI flags (case-insensitive):** `/S` (`/SILENT`), `/NOREBOOT`, `/NOIGFX`, `/XHCITAKEOVER`, `/NORAMLIMIT`, `/REINSTALL`, `/TRIM[:<ALL|Drive:|MiB>]` (zero-write FAT16/FAT32 NVMe SSD TRIM), `/EXTRACT:<dir>`, `/?` (`/H`).
- **Entering MS-DOS mode when booting from NVMe (Radxa X2L):** Once `nvme98.mpd` initializes the NVMe controller, it replaces SeaBIOS's real-mode NVMe queues, so a warm **Start → Shut Down → Restart in MS-DOS mode** (which exits protected mode without rebooting through BIOS) will hang or fail to read `COMMAND.COM`. To enter real-mode MS-DOS cleanly:
  - Hold `Ctrl` (or press `F8`) at boot and select **Command prompt only** (or set `BootGUI=0` in `C:\MSDOS.SYS` and launch Windows manually with `win`), **or**
  - Edit `C:\WINDOWS\Exit to Dos.pif` (or any DOS `.pif` shortcut) → **Properties → Program → Advanced → MS-DOS mode → Specify a new MS-DOS configuration** so Windows 98 performs a full reboot through SeaBIOS when switching to/from MS-DOS mode.
- **Pure MS-DOS audio:** For Sound Blaster 16 / OPL3 sound in pure MS-DOS mode on Intel HDA hardware, consider pairing with [SBEMU](https://github.com/crazii/SBEMU).

## How to Install Windows 2000 SP4 / Windows XP (32-bit) / XP x64

1. Attach the prepared disk to a VM (QEMU/KVM or VirtualBox) and complete **both Part 1 (text mode) and Part 2 (GUI mode)** of Windows 2000 SP4, Windows XP (32-bit), or Windows XP x64 Setup inside the VM.
2. Inside the VM desktop, copy your board's universal installer (`x2l.exe` for Radxa X2L, or `lpiota.exe` for LattePanda Iota) onto the disk and run boot-only prep:
   ```cmd
   x2l.exe /PREPAREBOOT
   ```
   *(or check **Prepare boot-only storage drivers ... (run inside VM)** and click **Prepare Boot** in the GUI)*. `/PREPAREBOOT` stages **only** that board's boot-storage drivers & INFs (`nvme2k`, `ahci2k`, `emmc2k`, `xhci2k`, `usbsto2k` on X2L; `emmc2k`, `xhci2k`, `usbsto2k` on Iota) as `Start=0` + `CriticalDeviceDatabase` + `SafeBoot`, without registering non-boot INFs or modifying VM devices.
3. Shut down the VM, move the disk to the target board, and boot under **stock ReBIOS**.
4. On first boot on real hardware, close/cancel any **Found New Hardware** wizards and run the installer normally (without `/PREPAREBOOT`) to register and install all remaining drivers, then reboot.

- **CLI flags (case-insensitive):** `/S` (`/SILENT`), `/NOREBOOT`, `/NOIGFX`, `/XHCITAKEOVER`, `/PREPAREBOOT` (boot-storage only, for VM→HW prep), `/TRIM[:<ALL|Drive:|MiB>]` (zero-write NTFS/FAT32/FAT16 NVMe SSD TRIM), `/EXTRACT:<dir>`, `/?` (`/H`).

## How to Install Windows NT 4.0 (SP6a)

ReBIOS handles USB keyboard & mouse as PS/2 i8042 indefinitely (`legacy_usb = true`, default) and provides Intel MP tables + virtual APIC/PIC. In `rebios.ini`, set:
```ini
cpuid_limit = true
```

1. Install **Windows NT 4.0** (apply SP6a for >4 GiB / >7.8 GiB partition support) inside a VM of your choice onto a prepared MBR disk.
2. Inside the VM, run boot-only prep using the board's universal installer:
   ```cmd
   x2l.exe /PREPAREBOOT
   ```
   *(or `lpiota.exe /PREPAREBOOT` for LattePanda Iota)*. This installs the board's boot-start (`Start=0`, `SCSI miniport`) storage drivers (`nvment4.sys`, `ahcint4.sys`, `emmcnt4.sys` on X2L; `emmcnt4.sys` on Iota) without touching VM video or network drivers.
3. Shut down the VM, move/clone the disk to the target board, and boot under **stock ReBIOS** (`cpuid_limit = true`).
4. On the NT 4.0 desktop, run `x2l.exe` (or `lpiota.exe`) normally to install the ReBIOS VBE/GOP + WC MTRR + 2D shadow + OpenGL ICD display stack (`igfxnt4.sys` + `igfxnt4d.dll` + `igfxglnt4.dll`), the CPU SIMD guard (`winsimdnt4.sys`), the Intel HD Audio driver (see below), and stage the Realtek RTL8111/8168h NDIS 4.0 network driver (`r8168nt4.sys` + `oemsetup.inf`) into `%SystemRoot%\X2LNT4` (or `LPIOTANT4`).
5. Click **Open Network CPL** → **Adapters** → **Add** → **Have Disk** → point to `%SystemRoot%\X2LNT4` (or `LPIOTANT4`) to bind TCP/IP to Realtek GbE, then reboot.

- **CLI flags (case-insensitive):** `/PREPAREBOOT`, `/SILENT`, `/TRIM[:<ALL|Drive:|MiB>]` (zero-write NTFS/FAT32/FAT16 NVMe SSD TRIM), `/UNPACK [dir]` (also includes `TXTSETUP.OEM` for F6 setup), `/HELP` (`/?`).

### NT 4.0 Audio (`hdant4.sys` + `hdant4.dll`)

NT 4.0 has no WDM/PortCls, so audio is the classic two-piece multimedia driver: a kernel driver (`hdant4.sys`, startup type System (`Start=1`), built on the shared HDA core) plus a user-mode WinMM driver (`hdant4.dll`, registered under `Drivers32` as `wave` + `mixer` + `midi`). The **Audio** checkbox in the installer sets both up; reboot to activate.

- **Outputs:** Realtek ALC269VC analog and the Intel HDMI/DP codec play simultaneously. HDMI/DP display audio is initialised lazily on first playback, so ReBIOS VGA/VBE is never disturbed at boot.
- **HDMI-safe formats:** NT 4.0 has no kernel mixer, and HDMI sinks drop 8-bit, mono or sub-32 kHz audio as silence. `44.1`/`48`/`96 kHz` 16-bit stereo plays bit-exact; every other PCM format (including the 11/22 kHz system sounds) is converted to 48 kHz 16-bit stereo by an integer-only resampler.
- **Volume Control** (`sndvol32.exe` and the tray icon): master volume and mute for playback; volume and mute for recording.
- **MIDI:** NT 4.0 has no software synthesizer, so `hdant4.dll` includes one: a 64-voice General MIDI style FM synth (16 channels, GM drum kit on channel 10, pitch bend, sustain, GM reset) exposed as the MIDI-out device "Intel HD Audio Synth (ReBIOS)" (`midi` in `Drivers32`). It sounds like a classic FM sound card, not sampled instruments. Select it in **Control Panel → Multimedia → MIDI** if it is not the default.
- **MIDI timing:** every message is time-stamped when it arrives and applied at its exact sample position, and the renderer is paced by a 1 ms timer, so note spacing stays even. The MIDI counters (`DiagMidiMsgs`, `DiagMidiMaxBurst`, `DiagMidiResyncs`, `DiagMidiFifoFull`, `DiagMidiLowQueue`, `DiagMidiSteals`, `DiagMidiPeakVoices`, `DiagMidiDropped`) and the mixer counters (`DiagMixStarved`, `DiagMixByTick`, `DiagMixByWrite`) are written under `Services\hdant4\Parameters` when the MIDI device closes.
- **Mixing:** the driver mixes up to 4 output streams, so MIDI, wave audio and system sounds can play together, from different programs. The first stream sets the hardware rate (44.1/48/96 kHz); later streams are resampled to it.
- **Microphone:** the hardware captures 48 kHz 16-bit stereo and the DLL converts to whatever format the application requests (for example Sound Recorder's 11025 Hz 8-bit mono). Best effort; not tested on hardware.
- **Diagnostics:** `HKLM\SYSTEM\CurrentControlSet\Services\hdant4\Parameters` holds `DiagPciId`, `DiagCodec`, `DiagHdmi`, `DiagPipes`, `DiagIrq`, `DiagOutRate` and `DiagUnderruns`. Set `DisableHdmiAudio` (DWORD 1) to skip HDMI/DP.

## Building from Source

```bash
make -j4 all       # Build shared drivers once, then package & verify dist/x2l/x2l.exe + dist/lpiota/lpiota.exe
make x2l           # Build & verify Radxa X2L packs only (dist/x2l/*)
make lpiota        # Build & verify LattePanda Iota packs only (dist/lpiota/*)
make nt4           # Build & verify Windows NT 4.0 packs for both boards
make drivers       # Compile all shared drivers into build/drivers/{win98,win2k,winxp64,nt4}/
make host-tests    # Run host ASan+UBSan, ABI, FP-safety, manifest, and kernel stack-frame tests
make qemu-tests    # Run all 13 bare-metal QEMU hardware-core tests
make analyze       # Run clang-tidy + Clang Static Analyzer across all C sources
```

Per-board, per-OS targets are also available: `make x2l-nt4`, `make x2l-win98`, `make x2l-win2k`, `make x2l-winxp64`, `make lpiota-nt4`, `make lpiota-win98`, `make lpiota-win2k`, `make lpiota-winxp64`.

Requires `i686-w64-mingw32-gcc`, `x86_64-w64-mingw32-gcc`, Open Watcom v2 (`/opt/watcom`), `qemu-system-i386`, and Python 3. Adding a new Intel ReBIOS board only requires a manifest under `boards/<board>.json` and adding its HWIDs to the shared INFs. See [DEVELOPMENT.md](DEVELOPMENT.md) for technical architecture and verification notes.

## License & Acknowledgments

This repository distributes standalone driver binaries, utilities, and installers under their respective open-source licenses (see [LICENSE](LICENSE), [drivers/display_igfx/LICENSE](drivers/display_igfx/LICENSE), and [drivers/cpu_simd/LICENSE](drivers/cpu_simd/LICENSE)):

- **CPU SIMD Enabler & Context Guard (`drivers/cpu_simd/`, `GPL-3.0`):** Adapted from **[`ages2001/WINSIMD`](https://github.com/ages2001/WINSIMD)** by **`ages2001`**, whose architectural lazy `#NM` (`CR0.TS`) + SMP Local APIC NMI context-guard design unlocks thread-safe `SSE..SSE4.2` and `AVX`/`AVX2` across Windows 9x, Windows NT 4.0, Windows 2000, and Windows XP. Built as strictly isolated standalone binaries under `GPL-3.0`.
- **Hardware Cores & Kernel Miniports (`common/hwcore/`, `drivers/*`, `GPL-2.0-only`):** Derived from and thanking the **Linux Kernel Contributors** (`r8169`, `hda`, `sdhci`, `xhci`, `usb-storage`, `i2c-designware`, `i2c-i801`, `pxa2xx-spi`, `intel-spi`, `mei`).
- **Windows 98 VBE/DIBENG Display Driver (`drivers/display_igfx/`, `MIT` / `BSD-3-Clause`):** Derived from **[`VMDisp9x`](https://github.com/JHRobotics/vmdisp9x)** — special thanks to **Jaroslav Hensl (`JHRobotics`)**, **Michal Necasek (`OS/2 Museum`)**, **Philip Kelley**, and **Andy Ritger**.
- **Legacy BIOS/CSM Firmware:** Designed for and tested with **[ReBIOS](https://github.com/ReBIOS-Project/ReBIOS)** on UEFI Class 3 Intel SBCs.
