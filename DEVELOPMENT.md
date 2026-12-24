# Development & Technical Reference

Architecture, hardware adaptation details, how to add a new board, and automated test coverage for the ReBIOS Retro Drivers packs (Radxa X2L and LattePanda Iota; Windows NT 4.0, 98 SE, 2000 SP4 / XP, XP x64). The Gemini Lake notes below were written for the Radxa X2L; the Windows NT 4.0 packs and the latest audio work are described in [README.md](README.md).

Contents: [Architecture](#architecture--shared-hardware-cores) · [Gemini Lake notes](#gemini-lake-specific-adaptations-vs-alder-lake-n) · [Adding Support for a New Board](#adding-support-for-a-new-board) · [Verification Suite](#verification-suite)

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

## Adding Support for a New Board

A board is a data file (`boards/<id>.json`) plus device IDs added to the shared drivers and INFs. Almost all driver code is shared: the hardware cores in `common/hwcore/` talk to standard controllers (NVMe, AHCI, SDHCI, xHCI, HD Audio, i801, DesignWare/LPSS), so a new board mostly needs **device IDs, a few platform facts, and verification on hardware**. Only a board with a genuinely new controller needs new driver code.

### Prerequisites

1. **ReBIOS must already boot the board** (stock `rebios.efi`) and run a simple OS (FreeDOS, or Windows 98 SE with safe defaults). The drivers target ReBIOS's virtual BIOS, ACPI and PCI view, not the bare firmware.
2. The board has an **Intel SoC the cores already support** (the HDA core, display setup and HDMI audio code know Gemini Lake and Alder Lake-N; newer Intel generations need checks, see *New SoC generation* below).

### Step 1: Collect data from a recent Linux

Boot a recent distribution (kernel 6.x, a live USB is fine) on the board through its normal UEFI firmware and run, as root:

```bash
sudo ./tools/collect_board_data.sh        # writes board-data-<host>-<date>/ and a .tar.gz
```

The script is best effort (a missing tool only skips that file). Install `pciutils usbutils dmidecode acpica-tools msr-tools intel-gpu-tools alsa-utils nvme-cli ethtool gpiod hdparm` first for the fullest result. Also write down the UEFI settings by hand (HPET on/off, Above-4G decoding, VT-x, Secure Boot) and note the board's firmware version. Why each item matters:

| Data | Source (in the output directory) | Used for |
|---|---|---|
| Every PCI device: vendor/device/subsystem IDs, class code, BAR layout, IRQ, bridges | `pci/lspci-nnvvv.txt`, `pci/lspci-tree.txt`, `pci/sysfs-devices.txt` | `required_hwids`, INF hardware IDs, `pci_bridge_hwids`, driver ID tables, BAR size and 64-bit BAR handling |
| Raw PCI config space of key devices (hostbridge `00:00.0`, GPU `00:02.0`, HDA, SDHCI, xHCI) | `pci/lspci-config-full.txt` | TOLUD / graphics aperture, HDA `TCSEL`/`DEVC`/clock-gating bits, SDHCI quirks, MSI/INTx capability |
| ACPI tables (DSDT/SSDT, MADT, HPET, DMAR, MCFG) and ACPI device list (`INT33A1`, `INT3453`, `PNP0C0C`, ...) | `acpi/*.dsl`, `acpi/acpi-devices.txt` | ACPI stub INFs (`rebios_acpi*.inf`), GPIO/I2C/UART instance counts, `_CRS` resources, anything that interacts with ReBIOS's synthetic ACPI (see the HPET note in section 7 above) |
| Physical memory map, I/O ports, IRQs | `system/iomem.txt`, `system/ioports.txt`, `system/interrupts.txt` | Above-4G BAR placement, MMIO windows for MTRR write-combining, which interrupts devices really use |
| CPU model and family, MTRR layout, selected MSRs (`0x2ff` default type, `0x200..0x20f` variable MTRRs, `0x277` PAT, `0xfe`, `0x770..0x774` HWP, `0xce`) | `cpu/*.txt` | `common/rebios_mtrr.h` WC solver (variable MTRR count, physical address bits), HWP driver, `cpuid_limit` needs |
| Display: GPU PCI ID, connectors, modes, EDID, aperture, i915 display / power-domain info | `gpu/*`, `pci/lspci-nnvvv.txt` | `igfx98` / `igfx2k` / `igfxnt4` ID lists, native GOP mode, framebuffer BAR and size, HDMI audio pipe and port numbering |
| Display-engine audio registers (power well `0x45404`, DC state `0x45504`, audio pin / frequency / per-pipe config `0x65xxx`, transcoder `0x60xxx`) | `gpu/intel_reg.txt`, `gpu/intel_audio_dump.txt` | `hda98.c` / `hdant4.c` HDMI audio bring-up (power well index, bit positions, pipe count per generation) |
| HD Audio: codec widget graph, vendor IDs, pin default config, ELD | `audio/proc-asound.txt` (`codec#*`, `eld#*`), `audio/alsa-info.txt` | `hda_core.c` codec parsing (analog path, jack auto-mute, EAPD, mic bias) and the HDMI codec vendor ID |
| Storage controllers: NVMe identify, MDTS; SATA/AHCI details; eMMC/SD capabilities and speed mode | `storage/*` | quirk flags, transfer limits, boot-storage `critical_db` entries |
| USB topology, hubs and onboard devices (RP2040, billboard, hubs) | `usb/lsusb-*.txt` | USB INFs, `rebios_usb_periph*.inf`, onboard CDC device IDs |
| Ethernet: NIC ID, revision, `ethtool -d` register dump | `net/ethtool.txt` | `r8168` driver IDs and revision quirks (or a new NIC driver) |
| LPSS I2C/UART/SPI, GPIO, SMBus, MEI, PMT/VSEC, SPI flash | `platform/*`, `pci/*`, `acpi/acpi-devices.txt` | per-instance device names (`\\.\I2CDW0..n`), `ACPI\INT34xx` GPIO IDs, which platform drivers apply |
| Kernel log | `system/dmesg.txt` | quirks Linux applies for the board, firmware warnings, which devices are disabled |

### Step 2: ReBIOS-side data (cannot come from Linux)

These describe what Windows actually sees under ReBIOS, so capture them with ReBIOS booting a simple OS:

- **The `$PIR` PCI IRQ routing table** (physical `F0000-FFFFF`) and the router device ID. Windows 98's PCI IRQ steering needs a board-specific miniport (`drivers/chipset/x2lirq98.c`, registered as `...\IRQMiniports\<router-id>`), or none if the router is handled by the generic path (LattePanda Iota uses `"irq_miniport": null`).
- **What ReBIOS exposes**: its ACPI tables, MP table, the VBE modes it offers, and the framebuffer address it reports. Compare with the Linux ACPI dump to see what ReBIOS synthesises.
- **Serial / debug log of the ReBIOS boot**, and the `rebios.ini` you used. Record any setting a driver depends on (the NT 4.0 packs need `cpuid_limit = true`).

### Step 3: Decide which shared drivers apply

| Device | Applies if... | What to change for the new board |
|---|---|---|
| Storage (`nvme*`, `ahci*`, `emmc*`) | The board has an NVMe / SATA AHCI / Intel SDHCI controller | NVMe and AHCI bind through the INF (including the generic `PCI\\CC_010802` / `CC_010601` class entries), so usually only the INF needs the new ID. SDHCI also filters IDs in C (`drivers/emmc_sdhci/emmc98.c`, plus per-ID quirks in `sdhci_core.c`). Add the controller to `critical_db` / `boot_services` in the manifest so `/PREPAREBOOT` works |
| USB (`xhci*`, `usbsto*`) | Intel xHCI | Add IDs to `xhci*.inf` (the driver itself is ID-agnostic); add the xHCI to `critical_db` |
| Display (`igfx*`) | Intel iGPU under ReBIOS GOP/VBE | Add the GPU ID to the display INFs (the drivers use the mode ReBIOS provides and are ID-agnostic). The audio drivers do probe the GPU (`hda98.c`, `hdant4.c`: family check on `00:02.0`), so a new GPU generation must be added there |
| Audio (`hda*`, `hdant4`) | Intel HDA + a codec the core parses | Add the controller ID to `hda98.inf` / `hda2k.inf` and to the preferred-ID list in `hdant4.c` (any Intel HDA is accepted by class code, but the known IDs are tried first); confirm the codec graph parses (see QEMU tests); check the display-engine register layout for the GPU generation |
| Network (`r8168*`) | Realtek RTL8111/8168 | Add the device/revision to the INF and driver ID table; a different NIC needs a new driver |
| Platform (`i2cdw`, `uartdw`, `spi*`, `gpio`, `i801smb`, `mei`, `hwp`, `ipmt`) | The SoC has the same LPSS/PCH blocks | Add IDs; instance names and counts come from ACPI / PCI enumeration |
| Chipset / bridges / ACPI stubs | Always | Add root-port and bridge IDs to `rebios_chipset*.inf` (`pci_bridge_hwids` for Win98) and any new ACPI IDs to `rebios_acpi*.inf` |

A quick way to find every place an ID matters is to search for the closest existing sibling, e.g. `grep -rniE "31CC|54C4|3198|54C8" drivers common boards`.

### Step 4: Create the manifest

Copy the closest board and edit it:

```bash
cp boards/lpiota.json boards/<id>.json
```

Top level: `id` (short, lowercase, used in file and directory names), `name`, `soc`. Under `os.win98`, `os.win2k`, `os.winxp64` and `os.nt4`:

- `exe_name`, `stage_dir`, `class_name`, `title`, `short_name`, `banner`, `intro`: installer branding and the staging directory. `exe_name` must be unique, e.g. `<id>98.exe`, `<id>2k.exe`, `<id>xp64.exe`, `<id>nt4.exe`.
- `group_labels`: exactly **7** entries, in the fixed order *Chipset, Storage (EMMC group), USB, Audio, Display, Network, Platform*. Use an empty string for a group the pack does not ship (the NT 4.0 packs leave several empty).
- `payload`: `[file, group, dest, boot_storage?]` rows. `group` is one of `CHIPSET EMMC USB AUDIO DISPLAY NET PLATFORM`. `dest` is `INF`, `SYS_DRIVERS`, `SYSTEM` or `IOSUBSYS`. The fourth field marks drivers installed by `/PREPAREBOOT` (boot storage). Only list files this board needs.
- `required_hwids` (Win98 and Win2k sections; the XP x64 verifier reuses the Win2k list): every hardware ID the INFs **must** cover. `verify_win98.py` / `verify_win2k.py` / `verify_winxp64.py` fail if one is missing from the INFs, which is the guard against forgetting an ID.
- Win98 only: `pci_bridge_hwids` (root ports to bind to the no-driver entry), `irq_miniport` (`{key, file, name}` or `null`).
- Win2k / NT 4.0: `boot_services` (service, sys file, load group, kind) and `critical_db` (`CriticalDeviceDatabase` keys such as `pci#ven_8086&dev_xxxx`) for every storage or USB controller the OS may boot from.

### Step 5: Wire it into the build

1. `Makefile`: add the board to `BOARDS := ...` and define `EXE98_<id>`, `EXE2K_<id>`, `EXEXP64_<id>`, `EXENT4_<id>` (these must equal the manifest `exe_name` values).
2. Add the new IDs to the INFs and C tables chosen in Step 3.
3. Update the board and hardware tables in `README.md`.
4. `tools/gen_compile_commands.py` analyses the installers against the `x2l` generated headers, so it needs no per-board change.

Then build and run the whole gate:

```bash
make <id>                                   # build and verify one board
make clean && make -j$(nproc) all           # all boards, must be warning-free
make host-tests && make qemu-tests && make analyze
```

`tools/verify_manifests.py` checks that the Makefile and manifests agree, payload files and source INFs exist, every `boot_services` file is marked as boot storage, and every `critical_db` ID is claimed by a boot-storage INF. `verify_win98.py`, `verify_win2k.py`, `verify_winxp64.py` and `verify_nt4.py` check that the manifest's `required_hwids` are covered by the INFs and that binaries only import what each OS provides.

### Step 6: Test on hardware (suggested order)

1. **Boot storage first.** Install the OS in a VM, run `<id>nt4.exe /PREPAREBOOT` (NT 4.0) or `<id>2k.exe /PREPAREBOOT` (Win2k / XP) and clone the disk to the board. For Win98, install from the board itself as described in the README. Then boot under ReBIOS. This proves storage, IRQ routing and the ReBIOS setup.
2. Chipset/bridges, then display (check `DiagStage` / `DiagMtrr*` under the display service key), network, USB, audio, platform buses.
3. Use the diagnostic registry values (`Services\<driver>\Diag*` and `Services\hdant4\Parameters`) when something misbehaves, and compare against the Linux data from Step 1.

### New SoC generation (not Gemini Lake / Alder Lake-N)

Expect real work in these areas, driven by the data from Step 1:

- **Display-engine audio registers** (`hda98.c`, `hdant4.c`): power-well request/state bits, transcoder and port numbering, `AUD_CONFIG` layout change between generations. Verify with `gpu/intel_reg.txt`.
- **MTRR / PAT**: variable MTRR count and physical address bits (`cpu/msr.txt`, `cpu/proc-mtrr.txt`) feed `common/rebios_mtrr.h`.
- **HWP / PMT drivers**: MSR and PMT telemetry layouts differ per CPU.
- **Quirks in the cores**: SDHCI, HDA clock gating (`MISCBDCGE`), and 64-bit BAR placement.

Add or extend a QEMU or host test for each new core behaviour so the next board does not regress it.

## Verification Suite

- **Static Verification:**
  - `make verify` (`tools/verify_win98.py dist/win98`): 16 PE32 drivers, NE16 `igfx98.drv`, LE32 `igfx98.vxd` + `usbmsc98.pdr`, `vmhal9x.dll`, `x2l98.exe`, 22 INFs / 49 custom + 2 inbox-HID HWIDs, strict DOS 8.3 & Win98 import whitelists.
  - `make verify-win2k` (`tools/verify_win2k.py dist/win2k`): 18 PE32 binaries + `x2l2k.exe`, 20 INFs / 38 HWIDs, strict Win2k SP4 import whitelist.
  - `make verify-winxp64` (`tools/verify_winxp64.py dist/winxp64`): 18 PE64 binaries + `x2lxp64.exe`, 20 `NTamd64` INFs / 38 HWIDs, strict XP x64 import whitelist.
- **Host Tests (`make host-tests`):**
  - `test_d3d_rast` & `test_rebios_mtrr` (ASan + UBSan) + `tools/verify_abi.py` (345 DDraw/D3D constants, FP-safety, kernel stack frames < 3072 B across all 59 object files).
- **Bare-Metal QEMU Tests (`make qemu-tests` — 14/14 PASS):**
  - `smoke`, `xhci`, `bot`, `xhci_bot`, `emmc`, `sdcard`, `nvme`, `ahci`, `hda`, `hda_micro`, `hda_alc269`, `hda_hdmi`, `hda_hdmi_glk` (`0x8086280D`), `i801`.
