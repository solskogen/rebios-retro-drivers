# Development & Technical Reference (Radxa X2L)

Architecture, Gemini Lake hardware adaptation details, and automated test coverage for the Radxa X2L driver packs (`dist/win98/x2l98.exe`, `dist/win2k/x2l2k.exe`, `dist/winxp64/x2lxp64.exe`).

## Architecture & Shared Hardware Cores

All three OS targets share portable, freestanding, zero-OS-header hardware cores under `common/hwcore/` and the 3-strategy SMP Write-Combining MTRR solver in [common/rebios_mtrr.h](common/rebios_mtrr.h):

- `common/hwcore/nvme_core.[ch]`: NVMe 1.0–1.4 controller core (Admin/IO queues with `QPRIO=MEDIUM` for Intel 600p/SM2260, Identify Controller/Namespace, PRP1/PRP2 SG DMA with DWORD-alignment & `MDTS` guards, Flush, clean `CC.SHN` shutdown, async IRQ). Both `nvme98.mpd` and `nvme2k.sys` run strictly ordered `QD=1` with 32-bit `scsiport`/HAL DMA (`Dma32BitAddresses = TRUE`), 64 KiB max transfer (`<= 16` physical breaks), and explicit PCI MSI/MSI-X disable across all OS targets for rock-solid NTFS/FAT32 stability.
- `common/hwcore/ahci_core.[ch]`: SATA AHCI 1.0–1.3.1 core (BAR5 ABAR, BIOS/OS handoff, port discovery, IDENTIFY, LBA48/LBA28 64-bit PRDT SG DMA, Flush, async IRQ).
- `common/hwcore/sdhci_core.[ch]`: SDHCI core supporting both **eMMC** (`CMD1`, 8-bit HS 52 MHz, Intel GLK quirks) and **SD/SDHC/SDXC** (`CMD8` -> `ACMD41` -> 4-bit `ACMD6`, CSD v1/v2, ADMA2 SG DMA + PIO fallback, automatic `CMD1 -> SD` fallback).
- `common/hwcore/xhci_core.[ch]` & `common/hwcore/usb_bot.[ch]`: Monolithic xHCI 1.0–1.2 + multi-tier hub + USB Mass Storage BOT stack.
- `common/hwcore/hda_core.[ch]`: Intel HDA CORB/RIRB + Realtek ALC269VC + Intel Gemini Lake HDMI (`0x8086280D`, vendor NID `0x0B` `0x781` unlock, CEA-861 InfoFrame DIP, mirror output).
- `common/hwcore/i801_core.[ch]`: Intel i801 SMBus controller core.

## Gemini Lake-Specific Adaptations (vs Alder Lake-N)

1. **Intel Display Engine v10 HDMI Audio Handoff (`drivers/audio_hda/hda98.c`):**
   - Recognizes Gemini Lake iGPU (`00:02.0`, `8086:3185`) alongside Gen12 (`0x46xx/9Axx/A7xx`).
   - Uses `SKL_PW_CTL_IDX_PW_2 = 15` (`bit 31` request / `bit 30` state in `HSW_PWR_WELL_CTL2` `0x45404`), skips Gen11+/Gen12+-only registers (`AUD_PIN_BUF_CTL`, `AUD_CONFIG_BE`), preserves BIOS `AUD_FREQ_CNTRL` (GLK 96 MHz 2T BCLK fallback if zero), and scans GLK's 3 transcoder pipes (A–C) with 3-bit port mask `[30:28]` (Port A = 0, Port B = 1, Port C = 2).
2. **Multi-Instance LPSS & GPIO Naming:**
   - Radxa X2L exposes **8× LPSS I2C** (`31AC..31BA`), **4× LPSS UART** (`31BC/31BE/31C0/31EE`), **3× LPSS SPI** (`31C2/31C4/31C6`), and **4× ACPI GPIO communities** (`INT3453:00..03`).
   - `i2cdw98.c`, `uartdw98.c`, `spipxa98.c`, and `gpioglk98.c` use atomic instance counters (`InterlockedIncrement`) and extension-owned `WCHAR SymLinkBuf[32]` buffers (`\Device\X2LI2C0..7`, `\Device\X2LUART0..3`, `\Device\X2LSPI0..2`, `\Device\X2LGPIO0..3`) to avoid `STATUS_OBJECT_NAME_COLLISION`.
3. **Gemini Lake SDHCI PCI IDs:**
   - `00:1c.0` (`8086:31CC`) = `GLK_EMMC` (bound to `emmc98.mpd` / `emmc2k.sys`, `Start=0`).
   - `8086:31CA` = `GLK_SD` (supported in `emmc98.mpd` / `emmc2k.sys` with `SDHCI_QUIRK_SD_CARD`).
   - `00:1e.0` (`8086:31D0`) = `GLK_SDIO` (bound cleanly to `NO_DRV` in `x2l_chipset*.inf`).
4. **4-Way Boot-Start Storage (`/PREPAREBOOT`):**
   - `x2l2k.exe /PREPAREBOOT` and `x2lxp64.exe /PREPAREBOOT` operate in **boot-only mode**: they extract and register only the 5 boot-storage drivers/INFs (`nvme2k.sys`, `ahci2k.sys`, `emmc2k.sys`, `xhci2k.sys`, `usbsto2k.sys`) as `Start=0` with `CriticalDeviceDatabase` and `SafeBoot\Minimal` + `SafeBoot\Network` entries, skipping non-boot INFs, `install_pass()`, and the VM reboot prompt. Running the installer normally on the X2L desktop then installs all remaining drivers in a single clean pass.
5. **CPU HWP / EIST Turbo Enabler (`drivers/cpu_hwp/hwp98.c`):**
   - Bound passively to Gemini Lake Host Bridge `PCI\VEN_8086&DEV_31F0` (since Gemini Lake has no PCI PMT VSEC device), enabling Intel HWP autonomous turbo or EIST burst turbo across all active CPUs and recording telemetry under `Services\hwp2k\Diag*`.
6. **64-bit BAR Support on XP x64:**
   - `nvme98.c`, `ahci98.c`, `emmc98.c`, and `hda98.c` allow `HighPart != 0` PCI BARs on `_WIN64` builds (matching Above-4G decoding on X2L where `00:0e.0` and `00:1c.0` can be placed at `0x7ffffxxxxx`).
7. **Real-Hardware Windows 2000 SP4 Findings (Stock ReBIOS `v0.16.0`):**
   - **UEFI HPET must be Disabled for Win2k / XP under stock ReBIOS `v0.16.0`:** X2L's AMI `PCI0._CRS` splits `WordIO` around ports `0x70–0x77` (using a small `IO` `0x47` descriptor instead), which causes ReBIOS `v0.16.0`'s `emit_legacy_devices()` to place synthetic `RRTC` (`PNP0B00`, IRQ 8) directly under `\_SB` outside `PCI0` when HPET is hidden, crashing pre-Vista `acpi.sys` (`STOP 0x1E (0xC0000005, acpi.sys+0x9AAA, 0, 0x10)` on Win2k SP4). Disabling HPET in UEFI Setup omits the `HPET` ACPI table so ReBIOS `hpet_any_hidden()` stays `false`, allowing `emit_legacy_devices()` to strip IRQ 8 from `\_SB.RRTC` via `\_SB.PCI0.SBRG.HPET` (inside `PCI0`).
   - **`usbstor2k.sys` `DO_POWER_PAGABLE` inheritance:** `Stor2kAddDevice` and `Stor2kCreateLunPdos` inherit `DO_POWER_PAGABLE` from `LowerDevice` / `fdo->Self` and only clear it after `Stor2kForwardUsageDown()` succeeds on `DeviceUsageTypePaging`. Previously, clearing `DO_POWER_PAGABLE` unconditionally caused `STOP 0x9F (0x00000100, ...)` on shutdown/reboot whenever booting from NVMe with a non-paging USB storage drive attached.
   - **`hda98.c` hardware-native PCM rates (`44100/48000/96000/192000 Hz`, 2-ch stereo render):** Replaced the continuous `8000–192000 Hz` range with 4 discrete `KSDATARANGE_AUDIO` entries matching the exact hardware intersection of ALC269VC (`0x560`) and Intel GLK HDMI (`0x7F0`), enforcing stereo on render and preferring `44100 Hz` on wildcard intersections with round-to-nearest software gain scaling (`+16384`). Verified crisp HDMI audio on real Radxa X2L hardware under Windows XP x64.

8. **Windows 98 SE Non-ACPI PCI IRQ Steering Miniport (`drivers/chipset/x2lirq98.c` → `x2lirq98.pci`):**
   - ReBIOS builds a valid Microsoft `$PIR` table (`F0000–FFFFF`) where every PCI pin uses `link = isa_irq + 1` and `bitmap = (1 << isa_irq)` with router `00:00.0` (`8086:31F0`, `compatible_router = 0`) and virtual ELCR at `0x4D0/0x4D1`.
   - `x2lirq98.pci` is a zero-import PE32 native DLL exporting `DriverEntry` (`__stdcall`) and the 7 `__cdecl` `PCIMP_IRQ*` entry points (`PCIMP_IRQInitialize`, `PCIMP_IRQExit`, `PCIMP_SetIRQ`, `PCIMP_GetIRQ`, `PCIMP_SetTrigger`, `PCIMP_GetTrigger`, `PCIMP_ValidateTable`), verified against Win98 SE `PCI.VXD` and `PCIMP.PCI`.
   - `x2l98.exe` deploys `x2lirq98.pci` to `%WINDIR%\SYSTEM\` and registers `HKLM\System\CurrentControlSet\Services\VxD\PCI\IRQMiniports\31F08086` (`Path="X2LIRQ98.PCI"`, `Instance=00 00 00 00`) plus `Options` (`bit 1` enabled, `bit 8` cleared) so Win98 `PCI.VXD` enables **IRQ Holder for PCI Steering** in non-ACPI mode without disabling any devices.

## Verification Suite

- **Static Verification:**
  - `make verify` (`tools/verify_win98.py dist/win98`): 16 PE32 drivers, NE16 `igfx98.drv`, LE32 `igfx98.vxd` + `usbmsc98.pdr`, `vmhal9x.dll`, `x2l98.exe`, 22 INFs / 49 custom + 2 inbox-HID HWIDs, strict DOS 8.3 & Win98 import whitelists.
  - `make verify-win2k` (`tools/verify_win2k.py dist/win2k`): 18 PE32 binaries + `x2l2k.exe`, 20 INFs / 38 HWIDs, strict Win2k SP4 import whitelist.
  - `make verify-winxp64` (`tools/verify_winxp64.py dist/winxp64`): 18 PE64 binaries + `x2lxp64.exe`, 20 `NTamd64` INFs / 38 HWIDs, strict XP x64 import whitelist.
- **Host Tests (`make host-tests`):**
  - `test_d3d_rast` & `test_rebios_mtrr` (ASan + UBSan) + `tools/verify_abi.py` (345 DDraw/D3D constants, FP-safety, kernel stack frames < 3072 B across all 59 object files).
- **Bare-Metal QEMU Tests (`make qemu-tests` — 14/14 PASS):**
  - `smoke`, `xhci`, `bot`, `xhci_bot`, `emmc`, `sdcard`, `nvme`, `ahci`, `hda`, `hda_micro`, `hda_alc269`, `hda_hdmi`, `hda_hdmi_glk` (`0x8086280D`), `i801`.
